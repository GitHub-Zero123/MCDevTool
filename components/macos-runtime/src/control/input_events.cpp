#include "input_events.hpp"

#include <cmath>
#include <format>

#include "fields.hpp"

namespace runtime {
    namespace {
        using Kind = InputEvent::Kind;

        constexpr std::size_t MaxEvents     = 256;
        constexpr std::size_t MaxTextBytes  = 4096;
        constexpr int         MaxWait       = 10000;
        constexpr int         MaxTotalWait  = 60000;
        constexpr int         MaxNotches    = 100;
        constexpr int         MaxTouch      = 9;
        constexpr double      MaxCoordinate = 100000;

        void readPosition(Fields& fields, InputEvent& event) {
            event.positioned = true;
            event.x          = fields.number("x", -MaxCoordinate, MaxCoordinate);
            event.y          = fields.number("y", -MaxCoordinate, MaxCoordinate);
        }

        std::vector<std::string> splitText(const Fields& fields, const std::string& text) {
            std::vector<std::string> parts;
            bool                     open = false;
            for (const char byte : text) {
                const bool control = static_cast<unsigned char>(byte) < 0x20 || byte == 0x7F;
                if (control && byte != '\n' && byte != '\b') {
                    fields.refuse("has a control character other than \\n and \\b in s");
                }
                if (!open || control) parts.emplace_back();
                parts.back() += byte;
                open          = !control;
            }
            return parts;
        }

        InputEvent parseEvent(const Json& value, const std::string& where) {
            Fields     fields(value, where);
            const auto type = fields.string("t");
            InputEvent event;
            if (type == "move") {
                event.kind = Kind::Move;
                readPosition(fields, event);
            } else if (type == "button") {
                event.kind = Kind::Button;
                event.code = fields.integer("button", 1, 3);
                event.down = fields.boolean("down");
                if (fields.has("x") || fields.has("y")) readPosition(fields, event);
            } else if (type == "look") {
                event.kind = Kind::Look;
                event.dx   = fields.number("dx", -MaxCoordinate, MaxCoordinate);
                event.dy   = fields.number("dy", -MaxCoordinate, MaxCoordinate);
            } else if (type == "wheel") {
                event.kind = Kind::Wheel;
                if (fields.has("dx")) event.dx = fields.number("dx", -MaxNotches, MaxNotches);
                if (fields.has("dy") || !fields.has("dx")) event.dy = fields.number("dy", -MaxNotches, MaxNotches);
                if (fields.has("x") || fields.has("y")) readPosition(fields, event);
            } else if (type == "key") {
                event.kind = Kind::Key;
                event.code = fields.integer("code", 1, 511);
                event.down = fields.boolean("down");
                if (fields.has("mods")) event.mods = fields.integer("mods", 0, 63);
                if (keyForCode(event.code) == nullptr) {
                    fields.refuse(std::format("has the code {}, which is not a key the game knows", event.code));
                }
            } else if (type == "text") {
                event.kind = Kind::Text;
                event.text = splitText(fields, fields.string("s", MaxTextBytes));
            } else if (type == "touch") {
                event.kind       = Kind::Touch;
                event.code       = fields.integer("id", 0, MaxTouch);
                const auto phase = fields.string("phase");
                if (phase == "move") {
                    event.phase = Input::TouchPhase::Move;
                } else if (phase == "end") {
                    event.phase = Input::TouchPhase::End;
                } else if (phase != "start") {
                    fields.refuse("must have the phase start, move or end");
                }
                readPosition(fields, event);
            } else if (type == "wait") {
                event.code = fields.integer("ms", 0, MaxWait);
            } else {
                fields.refuse("has an unknown t; it is one of move, button, look, wheel, key, text, touch, wait");
            }
            fields.end();
            return event;
        }
    } // namespace

    std::vector<InputEvent> parseInputEvents(const Json& events) {
        if (events.empty() || events.size() > MaxEvents) {
            throw InvalidRequest(std::format("events must have 1 to {} entries", MaxEvents));
        }
        std::vector<InputEvent> parsed;
        int                     waits = 0;
        for (const auto& event : events) {
            const auto index = parsed.size();
            try {
                parsed.push_back(parseEvent(event, std::format("events[{}]", index)));
            } catch (InvalidRequest& error) {
                error.index = static_cast<int>(index);
                throw;
            }
            if (parsed.back().kind == Kind::Wait) waits += parsed.back().code;
        }
        if (waits > MaxTotalWait) {
            throw InvalidRequest(std::format("waits must not exceed {} ms together", MaxTotalWait));
        }
        return parsed;
    }
} // namespace runtime
