#include "analyzer/signature_scanner.h"
#include "nwii/sha256.h"

namespace nwii {
namespace analyzer {

SignatureScanner::SignatureScanner() {
    signatures_ = {
        {"OSReport", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF},
         "097d4c3506b7d4dfe2496229f3e49f4e97e1af4124f281c78186a92430c29411"},
        {"IOS_Open", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFFFFFF, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000},
         "a747312b066227102e71991decdef6646ad5bcd731cc25492481c03c2dc00d04"},
        {"IOS_IoctlAsync", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFF0000, 0xFF000000, 0xFFFFFFFF, 0xFFFFFFFF},
         "fda5238dc098b54c53cfb711248d7a433a599c8ea915bf3ee053399d1a5faa2e"},
        {"IOS_Ioctl", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFF0000, 0xFF000000, 0xFFFFFFFF, 0xFFFFFFFF},
         "40d9361bfb8d787cfca1abdee0b34cdee2aa3eb3bcd9f9a01120ddb86fea0992"},
        {"IOS_IoctlvAsync", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFF0000, 0xFFFFFFFF, 0xFFFF0000, 0xFFFFFFFF},
         "15380dae00f00494db9c3b53d086b4a122c069d8262fa6a9bd61c91148dc3af1"},
        {"IOS_Ioctlv", {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF0000, 0xFFFF0000, 0xFF000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF},
         "383f9e228cc22a3320a1a324899f26d7d10864360f6fcf0be42114dcd8cdabcc"},
    };
}

std::string SignatureScanner::match(const std::vector<uint32_t>& instructions) const {
    for (const auto& sig : signatures_) {
        if (instructions.size() < sig.masks.size()) {
            continue;
        }
        Sha256 h;
        for (size_t i = 0; i < sig.masks.size(); ++i) {
            const uint32_t w = instructions[i] & sig.masks[i];
            const uint8_t b[4] = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w)};
            h.update(b, 4);
        }
        if (h.hex() == sig.sha256) {
            return sig.name;
        }
    }
    return "";
}

} 
} 
