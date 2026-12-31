#include "classes.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Security/Security.h>

#include "object.hpp"
#include "owned.hpp"

namespace runtime::java {
    namespace {
        using Bytes = std::vector<jbyte>;

        Owned<CFDataRef> toData(const Bytes& bytes) {
            return Owned<CFDataRef>{
                CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(bytes.data()), std::ssize(bytes))
            };
        }

        // SHA256withRSA。key 是 X.509 格式的公钥。
        bool verify(const Bytes& key, const Bytes& message, const Bytes& signature) {
            const void*                  names[]{kSecAttrKeyType, kSecAttrKeyClass};
            const void*                  values[]{kSecAttrKeyTypeRSA, kSecAttrKeyClassPublic};
            const Owned<CFDictionaryRef> kind{CFDictionaryCreate(
                nullptr,
                names,
                values,
                std::size(names),
                &kCFTypeDictionaryKeyCallBacks,
                &kCFTypeDictionaryValueCallBacks
            )};
            const Owned<SecKeyRef>       publicKey{SecKeyCreateWithData(toData(key).get(), kind.get(), nullptr)};
            return publicKey != nullptr
                && SecKeyVerifySignature(
                       publicKey.get(),
                       kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256,
                       toData(message).get(),
                       toData(signature).get(),
                       nullptr
                );
        }

        Bytes decodeBase64(std::string_view text) {
            constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            Bytes                      bytes;
            std::uint32_t              bits  = 0;
            int                        count = 0;
            for (const char letter : text) {
                const auto digit = digits.find(letter);
                if (digit == std::string_view::npos) continue; // 换行和末尾的 “=”
                bits   = bits << 6 | static_cast<std::uint32_t>(digit);
                count += 6;
                if (count >= 8) {
                    count -= 8;
                    bytes.push_back(static_cast<jbyte>(bits >> count));
                }
            }
            return bytes;
        }

        // 编码过的公钥，也充当由它生成的 PublicKey。
        struct Key : Object {
            using Object::Object;
            Bytes encoded;
        };
        struct Verifier : Object {
            using Object::Object;
            Bytes key;
            Bytes message;
        };
    } // namespace

    void defineSecurityClasses() {
        defineClass("java/security/spec/X509EncodedKeySpec")
            .instances<Key>()
            .add("<init>", [](Key& self, Bytes encoded) { self.encoded = std::move(encoded); });
        defineClass("java/security/KeyFactory")
            .add(
                "getInstance",
                "(Ljava/lang/String;)Ljava/security/KeyFactory;",
                [](std::string) { return findClass("java/security/KeyFactory").create(); }
            )
            .add("generatePublic", "(Ljava/security/spec/KeySpec;)Ljava/security/PublicKey;", [](Ref key) {
                return key;
            });
        defineClass("java/security/Signature")
            .instances<Verifier>()
            .add(
                "getInstance",
                "(Ljava/lang/String;)Ljava/security/Signature;",
                [](std::string) { return findClass("java/security/Signature").create(); }
            )
            .add(
                "initVerify",
                "(Ljava/security/PublicKey;)V",
                [](Verifier& self, Ref key) {
                    if (const auto* found = dynamic_cast<const Key*>(key.get())) self.key = found->encoded;
                }
            )
            .add(
                "update",
                [](Verifier& self, Bytes part) { self.message.insert(self.message.end(), part.begin(), part.end()); }
            )
            .add("verify", [](Verifier& self, Bytes signature) { return verify(self.key, self.message, signature); });
        defineClass("android/util/Base64").constant("DEFAULT", "I", {}).add("decode", [](std::string text, int) {
            return decodeBase64(text);
        });
        defineClass("java/util/Arrays").add("copyOfRange", [](Bytes source, int from, int to) {
            if (from < 0 || from > to) throw std::invalid_argument("copyOfRange");
            source.resize(std::max<std::size_t>(source.size(), to)); // 超出原来的部分是 0
            return Bytes(source.begin() + from, source.begin() + to);
        });
    }
} // namespace runtime::java
