#include "window.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <unistd.h>

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "../options.hpp"
#include "arrange.hpp"
#include "drawable_supply.hpp"
#include "graphics.hpp"
#include "main_thread.hpp"
#include "user_input.hpp"

namespace {
    using namespace runtime;

    constexpr NSWindowStyleMask Bare      = NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    constexpr NSWindowStyleMask Decorated = Bare | NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;

    NSString* const   Limited = @"LimitFrameRate"; // 菜单里的“限制帧率”，系统替每个用户记着
    std::atomic<int>  limit{60};                   // 见 frameLimit
    std::atomic<bool> synced{true};                // 画面跟着屏幕刷新走

    std::string utf8(NSString* text) { return text == nil ? "" : text.UTF8String; }

    // 输入法给的可能带格式。
    NSString* plain(id text) {
        return [text isKindOfClass:NSAttributedString.class] ? [static_cast<NSAttributedString*>(text) string] : text;
    }

    int modifiers(NSEvent* event) {
        const auto flags = event.modifierFlags;
        return ((flags & NSEventModifierFlagShift) != 0 ? Shift : 0)
             | ((flags & NSEventModifierFlagControl) != 0 ? Ctrl : 0)
             | ((flags & NSEventModifierFlagCommand) != 0 ? Command : 0)
             | ((flags & NSEventModifierFlagOption) != 0 ? Option : 0);
    }

    // 系统的坐标原点在主显示器左下角。
    double primaryHeight() { return NSScreen.screens.firstObject.frame.size.height; }

    Placement::Area fromTopLeft(NSRect rect) {
        return {
            static_cast<int>(std::lround(rect.origin.x)),
            static_cast<int>(std::lround(primaryHeight() - NSMaxY(rect))),
            static_cast<int>(std::lround(rect.size.width)),
            static_cast<int>(std::lround(rect.size.height))
        };
    }

    // 屏幕上的游戏窗口和别的普通窗口，由前到后。
    struct ScreenWindow {
        NSInteger       number = 0;
        bool            game   = false;
        Placement::Area frame;
    };
    std::vector<ScreenWindow> windowsOnScreen() {
        constexpr auto            options = kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements;
        NSArray* const            list    = CFBridgingRelease(::CGWindowListCopyWindowInfo(options, kCGNullWindowID));
        NSString* const           own     = NSProcessInfo.processInfo.processName;
        std::vector<ScreenWindow> windows;
        for (NSDictionary* window in list) {
            const auto item = [window](CFStringRef key) { return window[(__bridge NSString*)key]; };
            const bool game = [item(kCGWindowOwnerName) isEqual:own];
            if (!game && [item(kCGWindowLayer) intValue] != kCGNormalWindowLevel) continue;
            CGRect frame{};
            ::CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)item(kCGWindowBounds), &frame);
            windows.push_back({[item(kCGWindowNumber) integerValue], game, {
                                   static_cast<int>(frame.origin.x), static_cast<int>(frame.origin.y),
                                       static_cast<int>(frame.size.width), static_cast<int>(frame.size.height)
                               }});
        }
        return windows;
    }

    class CocoaWindow;
} // namespace

// ANGLE 从这一层要画布。
@interface GameLayer : CAMetalLayer
- (BOOL)ready;
@end

@interface GameView : NSView <NSTextInputClient>

@property(nonatomic) CocoaWindow* owner;
@property(nonatomic) BOOL         skipsNextMove;
@end

@interface GameWindow : NSWindow
@end

@interface GameDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>

@property(nonatomic) CocoaWindow* owner;
@end

namespace {
    // 视图和代理把事件转到这里。
    class CocoaWindow final : public Window {
    public:
        CocoaWindow(Input& input, std::function<void()> closing);

        [[nodiscard]] Host::Metrics metrics() const override { return {mNative.width, mNative.height, mScale}; }
        [[nodiscard]] bool          focused() const override { return mFocused; }
        [[nodiscard]] bool          minimized() const override { return mMinimized; }
        void                        setClipboard(std::string text) override;

        ANativeWindow* native() override { return &mNative; }
        Placement      placement() override;
        void           change(const WindowChange& change) override;
        std::string    clipboard() override;
        void           updateCursor() override;

        void show();
        void resized();
        void focusChanged(bool focused);
        void minimizedChanged(bool minimized) { mMinimized = minimized; }
        void limitFrames();
        void close() { mClosing(); }

        Input&    input;
        UserInput user{input};

    private:
        void place(const std::vector<Placement::Area>& games, std::size_t front);
        void decorate(bool decorated);
        void colorTitleBar(const std::array<int, 3>& color);
        void showFrameRate();

        [[nodiscard]] double pixelsPerPoint() const;

        std::function<void()> mClosing;
        ANativeWindow         mNative;
        std::atomic<double>   mScale{1};
        std::atomic<bool>     mFocused{false};
        std::atomic<bool>     mMinimized{false};
        bool                  mCursorLocked = false;
        NSString*             mTitle; // 后面还有帧数，见 showFrameRate
        unsigned long long    mFrames  = 0;
        double                mCounted = ::CACurrentMediaTime(); // 什么时候数到 mFrames
        GameWindow*           mWindow;
        GameView*             mView;
        GameDelegate*         mDelegate;
        id<NSObject>          mActivity;
    };
} // namespace

@implementation GameLayer {
    std::unique_ptr<runtime::DrawableSupply<id<CAMetalDrawable>>> _supply;
}

- (instancetype)init {
    if ((self = [super init]) != nil) {
        __unsafe_unretained GameLayer* const layer = self; // 和程序活得一样久

        _supply = std::make_unique<runtime::DrawableSupply<id<CAMetalDrawable>>>(
            [layer](__strong id<CAMetalDrawable>& drawable) {
                ::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); // 引擎的渲染线程在等它
                // 不及时放掉系统内部的引用，画布就还不回去。
                @autoreleasepool {
                    drawable = [layer drawableFromSystem];
                }
            }
        );
    }
    return self;
}

- (id<CAMetalDrawable>)drawableFromSystem {
    return [super nextDrawable];
}

- (BOOL)ready {
    return _supply->ready(synced);
}

- (id<CAMetalDrawable>)nextDrawable {
    // 窗口大小刚变过时，提前拿好的那块还是原来的大小。
    for (int attempt = 0;; ++attempt) {
        const id<CAMetalDrawable> drawable = _supply->next();
        const CGSize              wanted   = self.drawableSize;
        const bool                fits     = std::abs(static_cast<double>(drawable.texture.width) - wanted.width) < 1
                       && std::abs(static_cast<double>(drawable.texture.height) - wanted.height) < 1;
        if (fits || attempt == 3) return drawable;
    }
}
@end

@implementation GameWindow
// 没有标题栏的窗口默认得不到焦点。
- (BOOL)canBecomeKeyWindow {
    return YES;
}
- (BOOL)canBecomeMainWindow {
    return YES;
}
@end

@implementation GameView {
    NSString*   _marked;    // 输入法还没定下来的字
    NSRange     _selected;  // 其中选中的部分
    std::string _committed; // 处理当前这个键时输入法交出的字
    BOOL        _inKeyDown;
}

- (CALayer*)makeBackingLayer {
    return [GameLayer layer];
}
- (BOOL)isFlipped {
    return YES;
}
- (BOOL)isOpaque {
    return YES;
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    if (self.owner != nullptr) self.owner->resized();
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if (self.owner != nullptr) self.owner->resized();
}

// MARK: 鼠标

- (void)moved:(NSEvent*)event {
    const NSPoint at = [self convertPoint:event.locationInWindow fromView:nil];
    if (NSPointInRect(at, self.bounds)) {
        self.owner->updateCursor();
    } else if (NSEvent.pressedMouseButtons == 0) {
        return; // 在标题栏上
    }
    // 锁定指针时把光标挪到了画面中间，系统会把这段距离算进下一次移动。
    if (std::exchange(_skipsNextMove, NO)) return;
    const double scale = self.owner->metrics().scale;
    self.owner->user.moved(at.x * scale, at.y * scale, event.deltaX, event.deltaY);
}
- (void)button:(NSEvent*)event down:(BOOL)down {
    // 左 0、右 1、中 2，再多的键引擎不认识。
    if (event.buttonNumber > 2) return;
    [self moved:event];
    self.owner->user.button(static_cast<int>(event.buttonNumber) + 1, down);
}
- (void)mouseMoved:(NSEvent*)event {
    [self moved:event];
}
- (void)mouseDragged:(NSEvent*)event {
    [self moved:event];
}
- (void)rightMouseDragged:(NSEvent*)event {
    [self moved:event];
}
- (void)otherMouseDragged:(NSEvent*)event {
    [self moved:event];
}
- (void)mouseDown:(NSEvent*)event {
    [self button:event down:YES];
}
- (void)mouseUp:(NSEvent*)event {
    [self button:event down:NO];
}
- (void)rightMouseDown:(NSEvent*)event {
    [self button:event down:YES];
}
- (void)rightMouseUp:(NSEvent*)event {
    [self button:event down:NO];
}
- (void)otherMouseDown:(NSEvent*)event {
    [self button:event down:YES];
}
- (void)otherMouseUp:(NSEvent*)event {
    [self button:event down:NO];
}
- (void)scrollWheel:(NSEvent*)event {
    if (event.momentumPhase != NSEventPhaseNone) return; // 手指离开后的惯性
    // 按着 Shift 时系统把滚轮当成横向的。
    const double distance = event.scrollingDeltaY != 0 ? event.scrollingDeltaY : event.scrollingDeltaX;
    self.owner->user.scrolled(distance, event.hasPreciseScrollingDeltas, event.phase == NSEventPhaseBegan);
}

// MARK: 键盘

- (void)keyDown:(NSEvent*)event {
    auto&     input = self.owner->input;
    const int mods  = modifiers(event);
    _committed.clear();
    if (!input.listening()) {
        // 没有地方打字时不经过输入法，不然移动用的 W 会被它拿去拼字。
        if (self.hasMarkedText) {
            [self.inputContext discardMarkedText];
            _marked = nil;
            input.compose({});
        }
        if ((mods & (runtime::Ctrl | runtime::Command)) == 0) _committed = utf8(event.characters);
        if (_committed.size() != 1 || _committed[0] < ' ' || _committed[0] == 0x7F) _committed.clear();
        return self.owner->user.keyDown(event.keyCode, mods, _committed);
    }
    const BOOL composing = self.hasMarkedText;
    _inKeyDown           = YES;
    [self.inputContext handleEvent:event];
    _inKeyDown = NO;
    if (composing || self.hasMarkedText || _committed.size() > 1) {
        if (!_committed.empty()) input.type(_committed); // 这个键归输入法
    } else {
        self.owner->user.keyDown(event.keyCode, mods, _committed);
    }
}
- (void)keyUp:(NSEvent*)event {
    self.owner->user.keyUp(event.keyCode, modifiers(event));
}
- (void)flagsChanged:(NSEvent*)event {
    self.owner->user.modifierChanged(event.keyCode, modifiers(event));
}

- (void)insertText:(id)text replacementRange:(NSRange)range {
    NSString* const string = plain(text);
    _marked                = nil;
    // F1 之类的键也有“字符”，在这一段。
    if (string.length == 1 && [string characterAtIndex:0] >= 0xF700 && [string characterAtIndex:0] <= 0xF7FF) return;
    if (_inKeyDown) {
        _committed += utf8(string);
    } else {
        self.owner->input.type(utf8(string)); // 用鼠标点的候选字，或者表情面板
    }
}
- (void)setMarkedText:(id)text selectedRange:(NSRange)selected replacementRange:(NSRange)range {
    _marked   = plain(text);
    _selected = selected;
    self.owner->input.compose(utf8(_marked));
}
- (void)unmarkText {
    if (self.hasMarkedText) [self insertText:_marked replacementRange:NSMakeRange(NSNotFound, 0)];
}
- (BOOL)hasMarkedText {
    return _marked.length > 0;
}
- (NSRange)markedRange {
    return self.hasMarkedText ? NSMakeRange(0, _marked.length) : NSMakeRange(NSNotFound, 0);
}
- (NSRange)selectedRange {
    return self.hasMarkedText ? _selected : NSMakeRange(0, 0);
}
- (void)doCommandBySelector:(SEL)selector {
    // 回车、退格、方向键已经按键码处理了，这里再做就成了两次。
}
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText {
    return @[];
}
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actual {
    return nil;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    return NSNotFound;
}
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual {
    // 引擎不说文本框在哪里，候选字放在画面左下角，聊天框也在那里。
    const NSRect corner = NSMakeRect(24, NSMaxY(self.bounds) - 48, 1, 24);
    return [self.window convertRectToScreen:[self convertRect:corner toView:nil]];
}
@end

@implementation GameDelegate
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    self.owner->show();
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)application {
    self.owner->close();
    return NSTerminateLater; // 存好之后进程自己结束
}
- (BOOL)applicationSupportsSecureRestorableState:(NSApplication*)application {
    return YES;
}
- (BOOL)windowShouldClose:(NSWindow*)window {
    self.owner->close();
    return NO;
}
- (void)windowDidBecomeKey:(NSNotification*)notification {
    self.owner->focusChanged(true);
}
- (void)windowDidResignKey:(NSNotification*)notification {
    self.owner->focusChanged(false);
}
- (void)windowDidMiniaturize:(NSNotification*)notification {
    self.owner->minimizedChanged(true);
}
- (void)windowDidDeminiaturize:(NSNotification*)notification {
    self.owner->minimizedChanged(false);
}
- (void)windowDidChangeScreen:(NSNotification*)notification {
    self.owner->limitFrames();
}
- (void)windowDidChangeOcclusionState:(NSNotification*)notification {
    self.owner->limitFrames();
}
- (void)toggleFrameLimit:(NSMenuItem*)item {
    NSUserDefaults* const settings = NSUserDefaults.standardUserDefaults;
    [settings setBool:![settings boolForKey:Limited] forKey:Limited];
    self.owner->limitFrames();
}
- (BOOL)validateMenuItem:(NSMenuItem*)item {
    if (item.action == @selector(toggleFrameLimit:))
        item.state = [NSUserDefaults.standardUserDefaults boolForKey:Limited];
    return YES;
}
@end

namespace {
    NSMenu* makeMenu() {
        auto* const app = [[NSMenu alloc] initWithTitle:@"McdkRuntime"];
        [app addItemWithTitle:@"隐藏" action:@selector(hide:) keyEquivalent:@"h"];
        [app addItemWithTitle:@"退出" action:@selector(terminate:) keyEquivalent:@"q"];
        auto* const window = [[NSMenu alloc] initWithTitle:@"窗口"];
        [window addItemWithTitle:@"最小化" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
        [window addItemWithTitle:@"全屏幕" action:@selector(toggleFullScreen:) keyEquivalent:@"f"]
            .keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        [window addItemWithTitle:@"限制帧率" action:@selector(toggleFrameLimit:) keyEquivalent:@"l"];

        auto* const bar = [[NSMenu alloc] initWithTitle:@""];
        for (NSMenu* menu in @[ app, window ]) {
            [bar addItemWithTitle:menu.title action:nil keyEquivalent:@""].submenu = menu;
        }
        return bar;
    }

    CocoaWindow::CocoaWindow(Input& source, std::function<void()> closing)
    : input(source),
      mClosing(std::move(closing)) {
        input.attach(*this);
        // 按住字母是重复，不是选重音。
        [NSUserDefaults.standardUserDefaults registerDefaults:@{@"ApplePressAndHoldEnabled" : @NO}];
        // 窗口被挡住时系统会放慢整个程序，定时也会合并。允许 Mac 自己睡眠。
        mActivity = [NSProcessInfo.processInfo
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                              reason:@"游戏正在运行"];

        mDelegate       = [GameDelegate new];
        mDelegate.owner = this;
        [NSApplication sharedApplication];
        // 附属程序启动时不会被系统带到前台；窗口显示之后再给它程序坞图标。
        [NSApp setActivationPolicy:options().background ? NSApplicationActivationPolicyAccessory
                                                        : NSApplicationActivationPolicyRegular];
        NSApp.mainMenu = makeMenu();
        NSApp.delegate = mDelegate;

        auto title = "Minecraft " + options().gameDirectory.filename().string();
        if (!options().name.empty()) title = options().name + " · " + title;
        mTitle = @(title.c_str());
        [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer*) { showFrameRate(); }];

        mWindow                         = [[GameWindow alloc] initWithContentRect:NSZeroRect
                                                styleMask:Decorated
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
        mWindow.title                   = mTitle;
        mWindow.releasedWhenClosed      = NO;
        mWindow.restorable              = NO;
        mWindow.tabbingMode             = NSWindowTabbingModeDisallowed;
        mWindow.collectionBehavior      = NSWindowCollectionBehaviorFullScreenPrimary;
        mWindow.contentMinSize          = NSMakeSize(160, 160);
        mWindow.acceptsMouseMovedEvents = YES;
        mWindow.animationBehavior       = NSWindowAnimationBehaviorNone; // 慢慢放大时，别的程序看到的位置不对
        mWindow.backgroundColor         = NSColor.blackColor;            // 引擎画出第一帧之前看到的
        mWindow.delegate                = mDelegate;

        const double scale = pixelsPerPoint();
        [mWindow setContentSize:NSMakeSize(options().width / scale, options().height / scale)];
        mView                           = [[GameView alloc] initWithFrame:NSZeroRect]; // 窗口会把它撑满
        mView.owner                     = this;
        mView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
        mView.wantsLayer                = YES;
        mWindow.contentView             = mView;
        [mWindow makeFirstResponder:mView];
        mNative.layer = (__bridge void*)mView.layer;
        resized();
        limitFrames();
    }

    void CocoaWindow::show() {
        // 同时启动的几个轮流来，后一个才看得到前一个摆在哪里。
        NSString* const file = [NSTemporaryDirectory() stringByAppendingPathComponent:@"mcdk-window.lock"];
        const int       turn = ::open(file.fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        ::flock(turn, LOCK_EX);

        std::vector<Placement::Area> games;
        std::size_t                  front = 0; // 其中有几个在用户的窗口前面
        NSInteger                    back  = 0; // 其余的叠在最后面，这是最前面的那个
        for (const auto& window : windowsOnScreen()) {
            if (!window.game) {
                front = games.size();
                back  = 0;
            } else {
                games.push_back(window.frame);
                if (back == 0) back = window.number;
            }
        }
        place(games, options().background ? front : 0);
        if (!options().background) {
            [mWindow makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
        } else {
            // 盖住别的后台游戏的一部分，仍然在用户的窗口后面。
            if (back != 0) {
                [mWindow orderWindow:NSWindowAbove relativeTo:back];
            } else {
                [mWindow orderBack:nil];
            }
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        }

        // 过一小会儿别的程序才看得到它，等到了再让下一个来。
        [CATransaction flush];
        const auto frame  = placement().frame;
        const auto placed = [&](const ScreenWindow& window) {
            return window.number == mWindow.windowNumber && window.frame.x == frame.x && window.frame.y == frame.y;
        };
        for (int tries = 0; tries < 100 && std::ranges::none_of(windowsOnScreen(), placed); ++tries) ::usleep(5000);
        ::close(turn);
    }

    void CocoaWindow::place(const std::vector<Placement::Area>& games, std::size_t front) {
        [mWindow center];
        const auto place  = placement();
        auto       frame  = place.frame;
        frame.height     += place.titleBar;
        if (place.display && (options().background || !games.empty())) {
            frame = arrange(*place.display, frame.width, frame.height, games, front);
        }
        if (const auto x = options().x) frame.x = static_cast<int>(std::lround(*x / mScale));
        if (const auto y = options().y) frame.y = static_cast<int>(std::lround(*y / mScale));
        [mWindow setFrameTopLeftPoint:NSMakePoint(frame.x, primaryHeight() - frame.y)];
    }

    // 后台的画面总按视网膜屏的比例画：测试看到的不能随显示器变，窗口也不会占掉大半个普通屏幕。
    double CocoaWindow::pixelsPerPoint() const { return options().background ? 2 : mWindow.backingScaleFactor; }

    void CocoaWindow::resized() {
        if (mView.layer == nil) return; // 还在建
        const double scale        = pixelsPerPoint();
        const int    width        = static_cast<int>(std::lround(mView.bounds.size.width * scale));
        const int    height       = static_cast<int>(std::lround(mView.bounds.size.height * scale));
        mView.layer.contentsScale = scale; // ANGLE 用它乘以这一层的大小
        mScale                    = scale;
        const bool first          = mNative.width == 0;
        if (mNative.width.exchange(width) == width && mNative.height == height) return;
        mNative.height = height;
        if (!first) Game::instance().windowResized(width, height);
    }

    // 正在玩的时候不限。切到别的窗口后和屏幕一样快，把显卡让出来；后台启动的没有人盯着看，30 帧。指定了帧率时都用它。
    void CocoaWindow::limitFrames() {
        const bool visible = (mWindow.occlusionState & NSWindowOcclusionStateVisible) != 0;
        const int  screen  = static_cast<int>(mWindow.screen.maximumFramesPerSecond);
        if (options().frameRate != 0) {
            limit = options().frameRate;
        } else if (options().background) {
            limit = 30;
        } else if (mFocused && visible && ![NSUserDefaults.standardUserDefaults boolForKey:Limited]) {
            limit = 0;
        } else if (screen != 0) {
            limit = screen;
        }
        synced = limit != 0 && limit <= std::max(screen, 60);
        // 和屏幕同步时，交出去的画布到下一次刷新才能再用，显卡会停下来等它。
        static_cast<CAMetalLayer*>(mView.layer).displaySyncEnabled = synced;
    }

    void CocoaWindow::focusChanged(bool focused) {
        mFocused = focused;
        limitFrames();
        user.focusChanged(focused);
        updateCursor();
    }

    void CocoaWindow::updateCursor() {
        const bool lock = input.pointerLocked() && mFocused;
        // 点标题栏得到焦点时先不锁，等用户松开手、指针回到画面里，见 moved。
        if (lock == mCursorLocked || (lock && NSEvent.pressedMouseButtons != 0)) return;
        mCursorLocked = lock;
        if (lock) {
            // 藏起来的光标仍然决定点击落在哪个窗口上，把它放到画面中间。
            const NSRect view = [mWindow convertRectToScreen:[mView convertRect:mView.bounds toView:nil]];
            ::CGWarpMouseCursorPosition(::CGPointMake(NSMidX(view), primaryHeight() - NSMidY(view)));
            mView.skipsNextMove = YES;
            [NSCursor hide];
        } else {
            [NSCursor unhide];
        }
        ::CGAssociateMouseAndMouseCursorPosition(!lock);
    }

    Placement CocoaWindow::placement() {
        const NSRect frame   = mWindow.frame;
        const NSRect content = [mWindow contentRectForFrameRect:frame];
        Placement    place;
        place.frame        = fromTopLeft(frame);
        place.frame.width  = static_cast<int>(std::lround(content.size.width));
        place.frame.height = static_cast<int>(std::lround(content.size.height));
        place.titleBar     = static_cast<int>(std::lround(frame.size.height - content.size.height));
        place.topmost      = mWindow.level > NSNormalWindowLevel;
        place.fullscreen   = (mWindow.styleMask & NSWindowStyleMaskFullScreen) != 0;
        if (mWindow.screen != nil) place.display = fromTopLeft(mWindow.screen.visibleFrame);
        return place;
    }

    void CocoaWindow::change(const WindowChange& change) {
        const bool focused = mFocused;
        if (mMinimized && (change.minimized == false || change.activate)) {
            [mWindow deminiaturize:nil];
            if (options().background && !change.activate) [mWindow orderBack:nil];
        }
        if (change.dockIcon) {
            [NSApp setActivationPolicy:*change.dockIcon ? NSApplicationActivationPolicyRegular
                                                        : NSApplicationActivationPolicyAccessory];
        }
        if (change.decorated) decorate(*change.decorated); // 去掉标题栏时画面会变大，所以在改大小之前
        if (change.titleBarColor) colorTitleBar(*change.titleBarColor);
        if (change.opacity) mWindow.alphaValue = *change.opacity;
        if (change.title) mTitle = @(change.title->c_str());
        if (change.width || change.height) {
            // 左上角不动。
            NSRect       content = [mWindow contentRectForFrameRect:mWindow.frame];
            const double top     = NSMaxY(content);
            content.size.width   = change.width.value_or(static_cast<int>(std::lround(content.size.width)));
            content.size.height  = change.height.value_or(static_cast<int>(std::lround(content.size.height)));
            content.origin.y     = top - content.size.height;
            [mWindow setFrame:[mWindow frameRectForContentRect:content] display:YES];
        }
        if (change.x || change.y) {
            const auto now = fromTopLeft(mWindow.frame);
            [mWindow
                setFrameTopLeftPoint:NSMakePoint(change.x.value_or(now.x), primaryHeight() - change.y.value_or(now.y))];
        }
        if (change.topmost) mWindow.level = *change.topmost ? NSFloatingWindowLevel : NSNormalWindowLevel;
        // 收起程序坞图标时系统会把焦点交给别的程序。
        if (change.activate || (change.dockIcon && focused)) {
            [NSApp activateIgnoringOtherApps:YES];
            [mWindow makeKeyAndOrderFront:nil];
        }
        if (change.minimized == true) [mWindow miniaturize:nil];
    }

    void CocoaWindow::decorate(bool decorated) {
        const auto style = decorated ? Decorated : Bare;
        if ((mWindow.styleMask & NSWindowStyleMaskFullScreen) != 0 || mWindow.styleMask == style) return;
        NSString* const title = mWindow.title;
        mWindow.styleMask     = style;
        mWindow.title         = title; // 新的标题栏上没有
        [mWindow makeFirstResponder:mView];
    }

    void CocoaWindow::colorTitleBar(const std::array<int, 3>& color) {
        const auto [red, green, blue]      = color;
        mWindow.titlebarAppearsTransparent = YES;
        mWindow.backgroundColor = [NSColor colorWithSRGBRed:red / 255.0 green:green / 255.0 blue:blue / 255.0 alpha:1];
        // 标题的颜色跟着外观走，深色底要用浅色字。
        const double brightness = 0.299 * red + 0.587 * green + 0.114 * blue;
        mWindow.appearance =
            [NSAppearance appearanceNamed:brightness < 128 ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    }

    // 每秒一次。
    void CocoaWindow::showFrameRate() {
        const auto   frames = framesDrawn();
        const double now    = ::CACurrentMediaTime();
        const double rate   = static_cast<double>(frames - mFrames) / (now - mCounted);
        mFrames             = frames;
        mCounted            = now;
        mWindow.title       = [NSString stringWithFormat:@"%@ · %.0f FPS", mTitle, rate];
    }

    void CocoaWindow::setClipboard(std::string text) {
        onMainThread([text = std::move(text)] {
            NSString* const string = [NSString stringWithUTF8String:text.c_str()];
            if (string == nil) return; // 引擎给的不是合法的 UTF-8
            [NSPasteboard.generalPasteboard clearContents];
            [NSPasteboard.generalPasteboard setString:string forType:NSPasteboardTypeString];
        });
    }

    std::string CocoaWindow::clipboard() {
        return utf8([NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString]);
    }
} // namespace

namespace runtime {
    std::unique_ptr<Window> createWindow(Input& input, std::function<void()> closing) {
        @autoreleasepool {
            return std::make_unique<CocoaWindow>(input, std::move(closing));
        }
    }

    void runMainLoop() {
        [NSApp run];
        std::_Exit(0);
    }

    bool nextDrawableReady(void* layer) { return [(__bridge GameLayer*)layer ready]; }

    int frameLimit() { return limit; }
} // namespace runtime
