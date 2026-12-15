#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace nwii {
namespace analyzer {

// A function prologue named by digest, not by its words: SHA-256 of the first
// masks.size() instruction words, each ANDed with its mask (zero bits =
// operands that vary: stack offsets, branch targets), as big-endian bytes.
struct Signature {
    std::string name;
    std::vector<uint32_t> masks;
    std::string sha256;
};

class SignatureScanner {
public:
    SignatureScanner();

    
    std::string match(const std::vector<uint32_t>& instructions) const;

private:
    std::vector<Signature> signatures_;
};

} 
} 
