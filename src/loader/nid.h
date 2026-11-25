#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <array>

namespace Loader {

// Hachage SHA-1 pur C++20 pour le calcul des NIDs Sony Orbis PS4
inline uint64_t compute_ps4_nid(const std::string& symbol_name) {
    static constexpr uint8_t ORBIS_NID_KEY[16] = {
        0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
        0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30
    };

    const size_t msg_len = symbol_name.size() + sizeof(ORBIS_NID_KEY);
    const size_t total_len = ((msg_len + 9 + 63) / 64) * 64;
    std::array<uint8_t, 256> buf{}; // Suffisant pour noms jusqu'a ~230 octets, fallback dynamique si plus long

    auto compute_blocks = [](const uint8_t* data, size_t padded_len) -> uint64_t {
        uint32_t h0 = 0x67452301U;
        uint32_t h1 = 0xEFCDAB89U;
        uint32_t h2 = 0x98BADCFEU;
        uint32_t h3 = 0x10325476U;
        uint32_t h4 = 0xC3D2E1F0U;

        auto rotl = [](uint32_t x, uint32_t n) -> uint32_t {
            return (x << n) | (x >> (32 - n));
        };

        for (size_t offset = 0; offset < padded_len; offset += 64) {
            uint32_t w[80];
            for (int i = 0; i < 16; ++i) {
                w[i] = (static_cast<uint32_t>(data[offset + i * 4 + 0]) << 24) |
                       (static_cast<uint32_t>(data[offset + i * 4 + 1]) << 16) |
                       (static_cast<uint32_t>(data[offset + i * 4 + 2]) << 8)  |
                       (static_cast<uint32_t>(data[offset + i * 4 + 3]));
            }
            for (int i = 16; i < 80; ++i) {
                w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            }

            uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
            for (int i = 0; i < 80; ++i) {
                uint32_t f = 0, k = 0;
                if (i < 20) {
                    f = (b & c) | ((~b) & d);
                    k = 0x5A827999U;
                } else if (i < 40) {
                    f = b ^ c ^ d;
                    k = 0x6ED9EBA1U;
                } else if (i < 60) {
                    f = (b & c) | (b & d) | (c & d);
                    k = 0x8F1BBCDCU;
                } else {
                    f = b ^ c ^ d;
                    k = 0xCA62C1D6U;
                }
                uint32_t temp = rotl(a, 5) + f + e + k + w[i];
                e = d;
                d = c;
                c = rotl(b, 30);
                b = a;
                a = temp;
            }
            h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
        }

        // digest[0..3] = h0 (BE), digest[4..7] = h1 (BE) -> uint64 NID
        return (static_cast<uint64_t>(h0) << 32) | static_cast<uint64_t>(h1);
    };

    if (total_len <= buf.size()) {
        std::memcpy(buf.data(), symbol_name.data(), symbol_name.size());
        std::memcpy(buf.data() + symbol_name.size(), ORBIS_NID_KEY, sizeof(ORBIS_NID_KEY));
        buf[msg_len] = 0x80;
        uint64_t bit_len = static_cast<uint64_t>(msg_len) * 8ULL;
        for (int i = 0; i < 8; ++i) {
            buf[total_len - 1 - i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF);
        }
        return compute_blocks(buf.data(), total_len);
    } else {
        std::string dyn(total_len, '\0');
        std::memcpy(dyn.data(), symbol_name.data(), symbol_name.size());
        std::memcpy(dyn.data() + symbol_name.size(), ORBIS_NID_KEY, sizeof(ORBIS_NID_KEY));
        dyn[msg_len] = static_cast<char>(0x80);
        uint64_t bit_len = static_cast<uint64_t>(msg_len) * 8ULL;
        for (int i = 0; i < 8; ++i) {
            dyn[total_len - 1 - i] = static_cast<char>((bit_len >> (i * 8)) & 0xFF);
        }
        return compute_blocks(reinterpret_cast<const uint8_t*>(dyn.data()), total_len);
    }
}

inline std::string encode_ps4_b64_nid(uint64_t nid) {
    static constexpr char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    uint8_t bytes[8];
    std::memcpy(bytes, &nid, 8); // Little endian bytes matching PS4 symbol encoding

    std::string out(11, 'A');
    out[0]  = B64[(bytes[0] >> 2) & 0x3F];
    out[1]  = B64[((bytes[0] & 0x03) << 4) | ((bytes[1] >> 4) & 0x0F)];
    out[2]  = B64[((bytes[1] & 0x0F) << 2) | ((bytes[2] >> 6) & 0x03)];
    out[3]  = B64[bytes[2] & 0x3F];
    out[4]  = B64[(bytes[3] >> 2) & 0x3F];
    out[5]  = B64[((bytes[3] & 0x03) << 4) | ((bytes[4] >> 4) & 0x0F)];
    out[6]  = B64[((bytes[4] & 0x0F) << 2) | ((bytes[5] >> 6) & 0x03)];
    out[7]  = B64[bytes[5] & 0x3F];
    out[8]  = B64[(bytes[6] >> 2) & 0x3F];
    out[9]  = B64[((bytes[6] & 0x03) << 4) | ((bytes[7] >> 4) & 0x0F)];
    out[10] = B64[(bytes[7] & 0x0F) << 2];
    return out;
}

inline uint64_t decode_ps4_b64_nid(const std::string& name) {
    size_t hash_pos = name.find('#');
    std::string b64 = (hash_pos != std::string::npos) ? name.substr(0, hash_pos) : name;
    if (b64.size() != 11) return 0;

    auto b64_val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '-' || c == '/' || c == '_') return 63;
        return -1;
    };

    uint8_t bytes[8] = {0};
    uint32_t buf = 0;
    int bits = 0;
    int out_idx = 0;

    for (char c : b64) {
        int v = b64_val(c);
        if (v < 0) return 0;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_idx < 8) {
                bytes[out_idx++] = static_cast<uint8_t>((buf >> bits) & 0xFF);
            }
        }
    }

    uint64_t nid = 0;
    std::memcpy(&nid, bytes, sizeof(uint64_t));
    return nid;
}

} // namespace Loader
