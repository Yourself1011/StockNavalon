#pragma once

// Bytes as hexadecimal text, for the game's binary formats in one-line
// requests and answers (docs/oracle.md)

#include <stdexcept>
#include <string>

namespace oracle {

inline std::string toHex(const std::string &bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

inline std::string fromHex(const std::string &text) {
    auto digit = [](char c) {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        throw std::runtime_error("not hexadecimal");
    };
    if (text.size() % 2) {
        throw std::runtime_error("odd hexadecimal");
    }
    std::string out(text.size() / 2, '\0');
    for (std::size_t i = 0; i < out.size(); i++) {
        out[i] = static_cast<char>(digit(text[2 * i]) * 16 + digit(text[2 * i + 1]));
    }
    return out;
}

} // namespace oracle
