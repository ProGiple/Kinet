#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#ifdef KINET_HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/crypto.h>
#endif

#ifdef KINET_HAVE_LIBSODIUM
#include <sodium.h>
#endif

#ifdef KINET_HAVE_LIBCRYPT
#include <crypt.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace kinet::vm::crypto {

namespace detail {

inline constexpr uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

inline constexpr uint32_t rotl32(uint32_t x, uint32_t n) noexcept {
    return (x << n) | (x >> (32u - n));
}

inline constexpr uint64_t rotr64(uint64_t x, uint64_t n) noexcept {
    return (x >> n) | (x << (64u - n));
}

inline std::string toHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[data[i] & 0x0Fu];
    }
    return out;
}

inline void secureZero(void* ptr, size_t len) noexcept {
    if (!ptr || len == 0) return;
#ifdef KINET_HAVE_LIBSODIUM
    sodium_memzero(ptr, len);
#elif defined(KINET_HAVE_OPENSSL)
    OPENSSL_cleanse(ptr, len);
#else
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
#endif
}

inline void fillRandomBytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return;
#ifdef _WIN32
    using FnRtlGenRandom = unsigned char(__stdcall*)(void*, unsigned long);
    static FnRtlGenRandom rtlGenRandom = []() -> FnRtlGenRandom {
        HMODULE mod = LoadLibraryA("advapi32.dll");
        return mod ? reinterpret_cast<FnRtlGenRandom>(GetProcAddress(mod, "SystemFunction036")) : nullptr;
    }();
    if (rtlGenRandom && rtlGenRandom(out, static_cast<unsigned long>(len))) {
        return;
    }
#elif defined(__APPLE__)
    arc4random_buf(out, len);
    return;
#else
#if defined(__linux__)
    {
        size_t done = 0;
        while (done < len) {
            const ssize_t n = ::getrandom(out + done, len - done, 0);
            if (n > 0) {
                done += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        if (done == len) return;
    }
#endif
    const int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t done = 0;
        while (done < len) {
            const ssize_t n = ::read(fd, out + done, len - done);
            if (n > 0) {
                done += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ::close(fd);
        if (done == len) return;
    }
#endif
    std::random_device rd;
    for (size_t i = 0; i < len;) {
        const uint32_t v = rd();
        for (int b = 0; b < 4 && i < len; ++b, ++i) {
            out[i] = static_cast<uint8_t>((v >> (b * 8)) & 0xFFu);
        }
    }
}

} // namespace detail

// -------------------- Base64 / Base64URL --------------------

inline std::string base64Encode(std::string_view input, bool urlSafe = false) {
#ifdef KINET_HAVE_LIBSODIUM
    if (sodium_init() < 0) {}
    const int variant = urlSafe ? sodium_base64_VARIANT_URLSAFE_NO_PADDING
                                : sodium_base64_VARIANT_ORIGINAL;
    const size_t maxLen = sodium_base64_encoded_len(input.size(), variant);
    std::string out(maxLen, '\0');
    sodium_bin2base64(out.data(), out.size(),
                      reinterpret_cast<const unsigned char*>(input.data()), input.size(), variant);
    const size_t actualLen = std::strlen(out.c_str());
    out.resize(actualLen);
    return out;
#else
    static constexpr char kStd[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char kUrl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* alpha = urlSafe ? kUrl : kStd;
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < input.size()) {
        const uint32_t b = (static_cast<uint8_t>(input[i]) << 16) |
                           (static_cast<uint8_t>(input[i + 1]) << 8) |
                           static_cast<uint8_t>(input[i + 2]);
        out.push_back(alpha[(b >> 18) & 0x3Fu]);
        out.push_back(alpha[(b >> 12) & 0x3Fu]);
        out.push_back(alpha[(b >> 6) & 0x3Fu]);
        out.push_back(alpha[b & 0x3Fu]);
        i += 3;
    }
    const size_t rem = input.size() - i;
    if (rem == 1) {
        const uint32_t b = static_cast<uint8_t>(input[i]) << 16;
        out.push_back(alpha[(b >> 18) & 0x3Fu]);
        out.push_back(alpha[(b >> 12) & 0x3Fu]);
        if (!urlSafe) { out.push_back('='); out.push_back('='); }
    } else if (rem == 2) {
        const uint32_t b = (static_cast<uint8_t>(input[i]) << 16) |
                           (static_cast<uint8_t>(input[i + 1]) << 8);
        out.push_back(alpha[(b >> 18) & 0x3Fu]);
        out.push_back(alpha[(b >> 12) & 0x3Fu]);
        out.push_back(alpha[(b >> 6) & 0x3Fu]);
        if (!urlSafe) out.push_back('=');
    }
    return out;
#endif
}

inline std::string base64Decode(std::string_view input) {
#ifdef KINET_HAVE_LIBSODIUM
    if (sodium_init() < 0) {}
    if (input.empty()) return {};
    const bool isUrl = (input.find('-') != std::string_view::npos || input.find('_') != std::string_view::npos);
    const bool hasPad = (input.find('=') != std::string_view::npos);
    const int variant = isUrl
        ? (hasPad ? sodium_base64_VARIANT_URLSAFE : sodium_base64_VARIANT_URLSAFE_NO_PADDING)
        : (hasPad ? sodium_base64_VARIANT_ORIGINAL : sodium_base64_VARIANT_ORIGINAL_NO_PADDING);
    std::string out(input.size(), '\0');
    size_t binLen = 0;
    if (sodium_base642bin(reinterpret_cast<unsigned char*>(out.data()), out.size(),
                          input.data(), input.size(), "\r\n \t", &binLen, nullptr, variant) == 0) {
        out.resize(binLen);
        return out;
    }
    return {};
#else
    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    std::string out;
    out.reserve((input.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = -8;
    for (unsigned char c : input) {
        if (c == '=') break;
        const int d = val(c);
        if (d < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(d);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
            bits -= 8;
        }
    }
    return out;
#endif
}

// -------------------- SHA-1 (RFC 3174 / RFC 6455 WebSocket handshake) --------------------

inline std::array<uint8_t, 20> sha1Raw(std::string_view data) {
#ifdef KINET_HAVE_OPENSSL
    std::array<uint8_t, 20> out{};
    unsigned int outLen = 0;
    EVP_Digest(data.data(), data.size(), out.data(), &outLen, EVP_sha1(), nullptr);
    return out;
#else
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    std::vector<uint8_t> msg(data.begin(), data.end());
    const uint64_t bitLen = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));
    }

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            const size_t p = off + static_cast<size_t>(i * 4);
            w[i] = (static_cast<uint32_t>(msg[p]) << 24) |
                   (static_cast<uint32_t>(msg[p + 1]) << 16) |
                   (static_cast<uint32_t>(msg[p + 2]) << 8) |
                   static_cast<uint32_t>(msg[p + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = detail::rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
            const uint32_t tmp = detail::rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = detail::rotl32(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    std::array<uint8_t, 20> out{};
    const uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4]     = static_cast<uint8_t>((hs[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFu);
    }
    return out;
#endif
}

inline std::string sha1Hex(std::string_view data) {
    const auto raw = sha1Raw(data);
    return detail::toHex(raw.data(), raw.size());
}

inline std::string sha1Base64(std::string_view data) {
    const auto raw = sha1Raw(data);
    return base64Encode(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), false);
}

// -------------------- SHA-256 (FIPS 180-4) --------------------

inline std::array<uint8_t, 32> sha256Raw(std::string_view data) {
#ifdef KINET_HAVE_OPENSSL
    std::array<uint8_t, 32> out{};
    unsigned int outLen = 0;
    EVP_Digest(data.data(), data.size(), out.data(), &outLen, EVP_sha256(), nullptr);
    return out;
#else
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    std::vector<uint8_t> msg(data.begin(), data.end());
    const uint64_t bitLen = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));
    }

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            const size_t p = off + static_cast<size_t>(i * 4);
            w[i] = (static_cast<uint32_t>(msg[p]) << 24) |
                   (static_cast<uint32_t>(msg[p + 1]) << 16) |
                   (static_cast<uint32_t>(msg[p + 2]) << 8) |
                   static_cast<uint32_t>(msg[p + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = detail::rotr32(w[i - 15], 7) ^ detail::rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = detail::rotr32(w[i - 2], 17) ^ detail::rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = detail::rotr32(e, 6) ^ detail::rotr32(e, 11) ^ detail::rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = detail::rotr32(a, 2) ^ detail::rotr32(a, 13) ^ detail::rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = static_cast<uint8_t>((h[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFFu);
    }
    return out;
#endif
}

inline std::string sha256Hex(std::string_view data) {
    const auto raw = sha256Raw(data);
    return detail::toHex(raw.data(), raw.size());
}

// -------------------- SHA-512 (FIPS 180-4) --------------------

inline std::array<uint8_t, 64> sha512Raw(std::string_view data) {
#ifdef KINET_HAVE_OPENSSL
    std::array<uint8_t, 64> out{};
    unsigned int outLen = 0;
    EVP_Digest(data.data(), data.size(), out.data(), &outLen, EVP_sha512(), nullptr);
    return out;
#else
    static constexpr uint64_t kK[80] = {
        0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
        0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
        0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
        0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
    };
    uint64_t h[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
    };

    std::vector<uint8_t> msg(data.begin(), data.end());
    const uint64_t bitLen = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 128u) != 112u) msg.push_back(0u);
    for (int i = 0; i < 8; ++i) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));
    }

    for (size_t off = 0; off < msg.size(); off += 128) {
        uint64_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            const size_t p = off + static_cast<size_t>(i * 8);
            w[i] = (static_cast<uint64_t>(msg[p]) << 56) | (static_cast<uint64_t>(msg[p + 1]) << 48) |
                   (static_cast<uint64_t>(msg[p + 2]) << 40) | (static_cast<uint64_t>(msg[p + 3]) << 32) |
                   (static_cast<uint64_t>(msg[p + 4]) << 24) | (static_cast<uint64_t>(msg[p + 5]) << 16) |
                   (static_cast<uint64_t>(msg[p + 6]) << 8)  | static_cast<uint64_t>(msg[p + 7]);
        }
        for (int i = 16; i < 80; ++i) {
            const uint64_t s0 = detail::rotr64(w[i - 15], 1) ^ detail::rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const uint64_t s1 = detail::rotr64(w[i - 2], 19) ^ detail::rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 80; ++i) {
            const uint64_t S1 = detail::rotr64(e, 14) ^ detail::rotr64(e, 18) ^ detail::rotr64(e, 41);
            const uint64_t ch = (e & f) ^ ((~e) & g);
            const uint64_t t1 = hh + S1 + ch + kK[i] + w[i];
            const uint64_t S0 = detail::rotr64(a, 28) ^ detail::rotr64(a, 34) ^ detail::rotr64(a, 39);
            const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint64_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<uint8_t, 64> out{};
    for (int i = 0; i < 8; ++i) {
        for (int b = 0; b < 8; ++b) {
            out[i * 8 + b] = static_cast<uint8_t>((h[i] >> ((7 - b) * 8)) & 0xFFu);
        }
    }
    return out;
#endif
}

inline std::string sha512Hex(std::string_view data) {
    const auto raw = sha512Raw(data);
    return detail::toHex(raw.data(), raw.size());
}

// -------------------- HMAC-SHA256 & PBKDF2-HMAC-SHA256 --------------------

inline std::array<uint8_t, 32> hmacSha256Raw(std::string_view key, std::string_view msg) {
#ifdef KINET_HAVE_OPENSSL
    std::array<uint8_t, 32> out{};
    unsigned int outLen = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
         reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), out.data(), &outLen);
    return out;
#else
    uint8_t kPad[64]{};
    if (key.size() > 64) {
        auto hk = sha256Raw(key);
        std::memcpy(kPad, hk.data(), 32);
        detail::secureZero(hk.data(), hk.size());
    } else if (!key.empty()) {
        std::memcpy(kPad, key.data(), key.size());
    }
    std::string inner;
    inner.resize(64 + msg.size());
    for (size_t i = 0; i < 64; ++i) inner[i] = static_cast<char>(kPad[i] ^ 0x36u);
    if (!msg.empty()) std::memcpy(inner.data() + 64, msg.data(), msg.size());
    auto iHash = sha256Raw(inner);
    detail::secureZero(inner.data(), inner.size());

    std::string outer;
    outer.resize(64 + 32);
    for (size_t i = 0; i < 64; ++i) outer[i] = static_cast<char>(kPad[i] ^ 0x5cu);
    std::memcpy(outer.data() + 64, iHash.data(), 32);
    auto res = sha256Raw(outer);
    detail::secureZero(kPad, sizeof(kPad));
    detail::secureZero(iHash.data(), iHash.size());
    detail::secureZero(outer.data(), outer.size());
    return res;
#endif
}

inline std::string hmacSha256Hex(std::string_view key, std::string_view msg) {
    auto raw = hmacSha256Raw(key, msg);
    std::string hex = detail::toHex(raw.data(), raw.size());
    detail::secureZero(raw.data(), raw.size());
    return hex;
}

inline std::string pbkdf2Sha256Hex(std::string_view password,
                                   std::string_view salt,
                                   uint32_t iterations,
                                   uint32_t dkLen = 32) {
    if (iterations == 0) iterations = 1;
    if (iterations > 10000000u) iterations = 10000000u;
    if (dkLen == 0 || dkLen > 128) dkLen = 32;
#ifdef KINET_HAVE_OPENSSL
    std::vector<uint8_t> dk(dkLen);
    PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                      reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
                      static_cast<int>(iterations), EVP_sha256(),
                      static_cast<int>(dkLen), dk.data());
    std::string hex = detail::toHex(dk.data(), dk.size());
    detail::secureZero(dk.data(), dk.size());
    return hex;
#else
    std::vector<uint8_t> dk;
    dk.reserve(dkLen);
    const uint32_t blocks = (dkLen + 31u) / 32u;
    for (uint32_t blockIdx = 1; blockIdx <= blocks; ++blockIdx) {
        std::string sBuf;
        sBuf.reserve(salt.size() + 4);
        sBuf.append(salt);
        sBuf.push_back(static_cast<char>((blockIdx >> 24) & 0xFFu));
        sBuf.push_back(static_cast<char>((blockIdx >> 16) & 0xFFu));
        sBuf.push_back(static_cast<char>((blockIdx >> 8) & 0xFFu));
        sBuf.push_back(static_cast<char>(blockIdx & 0xFFu));
        auto u = hmacSha256Raw(password, sBuf);
        auto t = u;
        for (uint32_t iter = 1; iter < iterations; ++iter) {
            u = hmacSha256Raw(password, std::string_view(reinterpret_cast<const char*>(u.data()), u.size()));
            for (size_t j = 0; j < 32; ++j) t[j] ^= u[j];
        }
        const size_t take = std::min<size_t>(32, dkLen - dk.size());
        dk.insert(dk.end(), t.begin(), t.begin() + static_cast<ptrdiff_t>(take));
        detail::secureZero(u.data(), u.size());
        detail::secureZero(t.data(), t.size());
    }
    std::string hex = detail::toHex(dk.data(), dk.size());
    detail::secureZero(dk.data(), dk.size());
    return hex;
#endif
}

// -------------------- Constant-Time & Random --------------------

inline bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
#ifdef KINET_HAVE_LIBSODIUM
    return sodium_memcmp(a.data(), b.data(), a.size()) == 0;
#elif defined(KINET_HAVE_OPENSSL)
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
#else
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<uint8_t>(diff | (static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i])));
    }
    return diff == 0;
#endif
}

inline std::string randomHex(size_t numBytes) {
    if (numBytes == 0 || numBytes > 4096) numBytes = 16;
    std::vector<uint8_t> buf(numBytes);
#ifdef KINET_HAVE_LIBSODIUM
    if (sodium_init() < 0) {}
    randombytes_buf(buf.data(), buf.size());
#else
    detail::fillRandomBytes(buf.data(), buf.size());
#endif
    std::string hex = detail::toHex(buf.data(), buf.size());
    detail::secureZero(buf.data(), buf.size());
    return hex;
}

// -------------------- Bcrypt ($2b$, Eksblowfish) --------------------

namespace bcrypt_detail {

inline constexpr char kBcryptAlpha[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

inline constexpr uint32_t kOrigP[18] = {
    0x243f6a88u, 0x85a308d3u, 0x13198a2eu, 0x03707344u, 0xa4093822u, 0x299f31d0u,
    0x082efa98u, 0xec4e6c89u, 0x452821e6u, 0x38d01377u, 0xbe5466cfu, 0x34e90c6cu,
    0xc0ac29b7u, 0xc97c50ddu, 0x3f84d5b5u, 0xb5470917u, 0x9216d5d9u, 0x8979fb1bu
};

inline constexpr uint32_t kOrigS[4][256] = {
    {
        0xd1310ba6u, 0x98dfb5acu, 0x2ffd72dbu, 0xd01adfb7u, 0xb8e1afedu, 0x6a267e96u, 0xba7c9045u, 0xf12c7f99u,
        0x24a19947u, 0xb3916cf7u, 0x0801f2e2u, 0x858efc16u, 0x636920d8u, 0x71574e69u, 0xa458fea3u, 0xf4933d7eu,
        0x0d95748fu, 0x728eb658u, 0x718bcd58u, 0x82154aeeu, 0x7b54a41du, 0xc25a59b5u, 0x9c30d539u, 0x2af26013u,
        0xc5d1b023u, 0x286085f0u, 0xca417918u, 0xb8db38efu, 0x8e79dcb0u, 0x603a180eu, 0x6c9e0e8bu, 0xb01e8a3eu,
        0xd71577c1u, 0xbd314b27u, 0x78af2fdau, 0x55605c60u, 0xe65525f3u, 0xaa55ab94u, 0x57489862u, 0x63e81440u,
        0x55ca396au, 0x2aab10b6u, 0xb4cc5c34u, 0x1141e8ceu, 0xa15486afu, 0x7c72e993u, 0xb3ee1411u, 0x636fbc2au,
        0x2ba9c55du, 0x741831f6u, 0xce5c3e16u, 0x9b87931eu, 0xafd6ba33u, 0x6c24cf5cu, 0x7a325381u, 0x28958677u,
        0x3b8f4898u, 0x6b4bb9afu, 0xc4bfe81bu, 0x66282193u, 0x61d809ccu, 0xfb21a991u, 0x487cac60u, 0x5dec8032u,
        0xef845d5du, 0xe98575b1u, 0xdc262302u, 0xeb651b88u, 0x23893e81u, 0xd396acc5u, 0x0f6d6ff3u, 0x83f44239u,
        0x2e0b4482u, 0xa4842004u, 0x69c8f04au, 0x9e1f9b5eu, 0x21c66842u, 0xf6e96c9au, 0x670c9c61u, 0xabd388f0u,
        0x6a51a0d2u, 0xd8542f68u, 0x960fa728u, 0xab5133a3u, 0x6eef0b6cu, 0x137a3be4u, 0xba3bf050u, 0x7efb2a98u,
        0xa1f1651du, 0x39af0176u, 0x66ca593eu, 0x82430e88u, 0x8cee8619u, 0x456f9fb4u, 0x7d84a5c3u, 0x3b8b5ebeu,
        0xe06f75d8u, 0x85c12073u, 0x401a449fu, 0x56c16aa6u, 0x4ed3aa62u, 0x363f7706u, 0x1bfedf72u, 0x429b023du,
        0x37d0d724u, 0xd00a1248u, 0xdb0fead3u, 0x49f1c09bu, 0x075372c9u, 0x80991b7bu, 0x25d479d8u, 0xf6e8def7u,
        0xe3fe501au, 0xb6794c3bu, 0x976ce0bdu, 0x04c006bau, 0xc1a94fb6u, 0x409f60c4u, 0x5e5c9ec2u, 0x196a2463u,
        0x68fb6fafu, 0x3e6c53b5u, 0x1339b2ebu, 0x3b52ec6fu, 0x6dfc511fu, 0x9b30952cu, 0xcc814544u, 0xaf5ebd09u,
        0xbee3d004u, 0xde334afdu, 0x660f2807u, 0x192e4bb3u, 0xc0cba857u, 0x45c8740fu, 0xd20b5f39u, 0xb9d3fbdbu,
        0x5579c0bdu, 0x1a60320au, 0xd6a100c6u, 0x402c7279u, 0x679f25feu, 0xfb1fa3ccu, 0x8ea5e9f8u, 0xdb3222f8u,
        0x3c7516dfu, 0xfd616b15u, 0x2f501ec8u, 0xad0552abu, 0x323db5fau, 0xfd238760u, 0x53317b48u, 0x3e00df82u,
        0x9e5c57bbu, 0xca6f8ca0u, 0x1a87562eu, 0xdf1769dbu, 0xd542a8f6u, 0x287effc3u, 0xac6732c6u, 0x8c4f5573u,
        0x695b27b0u, 0xbbca58c8u, 0xe1ffa35du, 0xb8f011a0u, 0x10fa3d98u, 0xfd2183b8u, 0x4afcb56cu, 0x2dd1d35bu,
        0x9a53e479u, 0xb6f84565u, 0xd28e49bcu, 0x4bfb9790u, 0xe1ddf2dau, 0xa4cb7e33u, 0x62fb1341u, 0xcee4c6e8u,
        0xef20cadau, 0x36774c01u, 0xd07e9efeu, 0x2bf11fb4u, 0x95dbda4du, 0xae909198u, 0xeaad8e71u, 0x6b93d5a0u,
        0xd08ed1d0u, 0xafc725e0u, 0x8e3c5b2fu, 0x8e7594b7u, 0x8ff6e2fbu, 0xf2122b64u, 0x8888b812u, 0x900df01cu,
        0x4fad5ea0u, 0x688fc31cu, 0xd1cff191u, 0xb3a8c1adu, 0x2f2f2218u, 0xbe0e1777u, 0xea752dfeu, 0x8b021fa1u,
        0xe5a0cc0fu, 0xb56f74e8u, 0x18acf3d6u, 0xce89e299u, 0xb4a84fe0u, 0xfd13e0b7u, 0x7cc43b81u, 0xd2ada8d9u,
        0x165fa266u, 0x80957705u, 0x93cc7314u, 0x211a1477u, 0xe6ad2065u, 0x77b5fa86u, 0xc75442f5u, 0xfb9d35cfu,
        0xebcdaf0cu, 0x7b3e89a0u, 0xd6411bd3u, 0xae1e7e49u, 0x00250e2du, 0x2071b35eu, 0x226800bbu, 0x57b8e0afu,
        0x2464369bu, 0xf009b91eu, 0x5563911du, 0x59dfa6aau, 0x78c14389u, 0xd95a537fu, 0x207d5ba2u, 0x02e5b9c5u,
        0x83260376u, 0x6295cfa9u, 0x11c81968u, 0x4e734a41u, 0xb3472dcau, 0x7b14a94au, 0x1b510052u, 0x9a532915u,
        0xd60f573fu, 0xbc9bc6e4u, 0x2b60a476u, 0x81e67400u, 0x08ba6fb5u, 0x571be91fu, 0xf296ec6bu, 0x2a0dd915u,
        0xb6636521u, 0xe7b9f9b6u, 0xff34052eu, 0xc5855664u, 0x53b02d5du, 0xa99f8fa1u, 0x08ba4799u, 0x6e85076au
    },
    {
        0x4b7a70e9u, 0xb5b32944u, 0xdb75092eu, 0xc4192623u, 0xad6ea6b0u, 0x49a7df7du, 0x9cee60b8u, 0x8fedb266u,
        0xecaa8c71u, 0x699a17ffu, 0x5664526cu, 0xc2b19ee1u, 0x193602a5u, 0x75094c29u, 0xa0591340u, 0xe4183a3eu,
        0x3f54989au, 0x5b429d65u, 0x6b8fe4d6u, 0x99f73fd6u, 0xa1d29c07u, 0xefe830f5u, 0x4d2d38e6u, 0xf0255dc1u,
        0x4cdd2086u, 0x8470eb26u, 0x6382e9c6u, 0x021ecc5eu, 0x09686b3fu, 0x3ebaefc9u, 0x3c971814u, 0x6b6a70a1u,
        0x687f3584u, 0x52a0e286u, 0xb79c5305u, 0xaa500737u, 0x3e07841cu, 0x7fdeae5cu, 0x8e7d44ecu, 0x5716f2b8u,
        0xb03ada37u, 0xf0500c0du, 0xf01c1f04u, 0x0200b3ffu, 0xae0cf51au, 0x3cb574b2u, 0x25837a58u, 0xdc0921bdu,
        0xd19113f9u, 0x7ca92ff6u, 0x94324773u, 0x22f54701u, 0x3ae5e581u, 0x37c2dadcu, 0xc8b57634u, 0x9af3dda7u,
        0xa9446146u, 0x0fd0030eu, 0xecc8c73eu, 0xa4751e41u, 0xe238cd99u, 0x3bea0e2fu, 0x3280bba1u, 0x183eb331u,
        0x4e548b38u, 0x4f6db908u, 0x6f420d03u, 0xf60a04bfu, 0x2cb81290u, 0x24977c79u, 0x5679b072u, 0xbcaf89afu,
        0xde9a771fu, 0xd9930810u, 0xb38bae12u, 0xdccf3f2eu, 0x5512721fu, 0x2e6b7124u, 0x501adde6u, 0x9f84cd87u,
        0x7a584718u, 0x7408da17u, 0xbc9f9abcu, 0xe94b7d8cu, 0xec7aec3au, 0xdb851dfau, 0x63094366u, 0xc464c3d2u,
        0xef1c1847u, 0x3215d908u, 0xdd433b37u, 0x24c2ba16u, 0x12a14d43u, 0x2a65c451u, 0x50940002u, 0x133ae4ddu,
        0x71dff89eu, 0x10314e55u, 0x81ac77d6u, 0x5f11199bu, 0x043556f1u, 0xd7a3c76bu, 0x3c11183bu, 0x5924a509u,
        0xf28fe6edu, 0x97f1fbfau, 0x9ebabf2cu, 0x1e153c6eu, 0x86e34570u, 0xeae96fb1u, 0x860e5e0au, 0x5a3e2ab3u,
        0x771fe71cu, 0x4e3d06fau, 0x2965dcb9u, 0x99e71d0fu, 0x803e89d6u, 0x5266c825u, 0x2e4cc978u, 0x9c10b36au,
        0xc6150ebau, 0x94e2ea78u, 0xa5fc3c53u, 0x1e0a2df4u, 0xf2f74ea7u, 0x361d2b3du, 0x1939260fu, 0x19c27960u,
        0x5223a708u, 0xf71312b6u, 0xebadfe6eu, 0xeac31f66u, 0xe3bc4595u, 0xa67bc883u, 0xb17f37d1u, 0x018cff28u,
        0xc332ddefu, 0xbe6c5aa5u, 0x65582185u, 0x68ab9802u, 0xeecea50fu, 0xdb2f953bu, 0x2aef7dadu, 0x5b6e2f84u,
        0x1521b628u, 0x29076170u, 0xecdd4775u, 0x619f1510u, 0x13cca830u, 0xeb61bd96u, 0x0334fe1eu, 0xaa0363cfu,
        0xb5735c90u, 0x4c70a239u, 0xd59e9e0bu, 0xcbaade14u, 0xeecc86bcu, 0x60622ca7u, 0x9cab5cabu, 0xb2f3846eu,
        0x648b1eafu, 0x19bdf0cau, 0xa02369b9u, 0x655abb50u, 0x40685a32u, 0x3c2ab4b3u, 0x319ee9d5u, 0xc021b8f7u,
        0x9b540b19u, 0x875fa099u, 0x95f7997eu, 0x623d7da8u, 0xf837889au, 0x97e32d77u, 0x11ed935fu, 0x16681281u,
        0x0e358829u, 0xc7e61fd6u, 0x96dedfa1u, 0x7858ba99u, 0x57f584a5u, 0x1b227263u, 0x9b83c3ffu, 0x1ac24696u,
        0xcdb30aebu, 0x532e3054u, 0x8fd948e4u, 0x6dbc3128u, 0x58ebf2efu, 0x34c6ffeau, 0xfe28ed61u, 0xee7c3c73u,
        0x5d4a14d9u, 0xe864b7e3u, 0x42105d14u, 0x203e13e0u, 0x45eee2b6u, 0xa3aaabeau, 0xdb6c4f15u, 0xfacb4fd0u,
        0xc742f442u, 0xef6abbb5u, 0x654f3b1du, 0x41cd2105u, 0xd81e799eu, 0x86854dc7u, 0xe44b476au, 0x3d816250u,
        0xcf62a1f2u, 0x5b8d2646u, 0xfc8883a0u, 0xc1c7b6a3u, 0x7f1524c3u, 0x69cb7492u, 0x47848a0bu, 0x5692b285u,
        0x095bbf00u, 0xad19489du, 0x1462b174u, 0x23820e00u, 0x58428d2au, 0x0c55f5eau, 0x1dadf43eu, 0x233f7061u,
        0x3372f092u, 0x8d937e41u, 0xd65fecf1u, 0x6c223bdau, 0x7cde3759u, 0xcbee7460u, 0x4085f2a7u, 0xce77326eu,
        0xa6078084u, 0x19f8509eu, 0xe8efd855u, 0x61d99735u, 0xa969a7aau, 0xc50c06c2u, 0x5a04abfcu, 0x800bcadcu,
        0x9e447a2eu, 0xc3453484u, 0xfdd56705u, 0x0e1e9ec9u, 0xdb73dbd3u, 0x105588cdu, 0x675fda79u, 0xe3674340u,
        0xc5c43465u, 0x713e38d8u, 0x3d28f89eu, 0xf16dff20u, 0x153e21e7u, 0x8fb03d4au, 0xe6e39f2bu, 0xdb83adf7u
    },
    {
        0xe93d5a68u, 0x948140f7u, 0xf64c261cu, 0x94692934u, 0x411520f7u, 0x7602d4f7u, 0xbcf46b2eu, 0xd4a20068u,
        0xd4082471u, 0x3320f46au, 0x43b7d4b7u, 0x500061afu, 0x1e39f62eu, 0x97244546u, 0x14214f74u, 0xbf8b8840u,
        0x4d95fc1du, 0x96b591afu, 0x70f4ddd3u, 0x66a02f45u, 0xbfbc09ecu, 0x03bd9785u, 0x7fac6dd0u, 0x31cb8504u,
        0x96eb27b3u, 0x55fd3941u, 0xda2547e6u, 0xabca0a9au, 0x28507825u, 0x530429f4u, 0x0a2c86dau, 0xe9b66dfbu,
        0x68dc1462u, 0xd7486900u, 0x680ec0a4u, 0x27a18deeu, 0x4f3ffea2u, 0xe887ad8cu, 0xb58ce006u, 0x7af4d6b6u,
        0xaace1e7cu, 0xd3375fecu, 0xce78a399u, 0x406b2a42u, 0x20fe9e35u, 0xd9f385b9u, 0xee39d7abu, 0x3b124e8bu,
        0x1dc9faf7u, 0x4b6d1856u, 0x26a36631u, 0xeae397b2u, 0x3a6efa74u, 0xdd5b4332u, 0x6841e7f7u, 0xca7820fbu,
        0xfb0af54eu, 0xd8feb397u, 0x454056acu, 0xba489527u, 0x55533a3au, 0x20838d87u, 0xfe6ba9b7u, 0xd096954bu,
        0x55a867bcu, 0xa1159a58u, 0xcca92963u, 0x99e1db33u, 0xa62a4a56u, 0x3f3125f9u, 0x5ef47e1cu, 0x9029317cu,
        0xfdf8e802u, 0x04272f70u, 0x80bb155cu, 0x05282ce3u, 0x95c11548u, 0xe4c66d22u, 0x48c1133fu, 0xc70f86dcu,
        0x07f9c9eeu, 0x41041f0fu, 0x404779a4u, 0x5d886e17u, 0x325f51ebu, 0xd59bc0d1u, 0xf2bcc18fu, 0x41113564u,
        0x257b7834u, 0x602a9c60u, 0xdff8e8a3u, 0x1f636c1bu, 0x0e12b4c2u, 0x02e1329eu, 0xaf664fd1u, 0xcad18115u,
        0x6b2395e0u, 0x333e92e1u, 0x3b240b62u, 0xeebeb922u, 0x85b2a20eu, 0xe6ba0d99u, 0xde720c8cu, 0x2da2f728u,
        0xd0127845u, 0x95b794fdu, 0x647d0862u, 0xe7ccf5f0u, 0x5449a36fu, 0x877d48fau, 0xc39dfd27u, 0xf33e8d1eu,
        0x0a476341u, 0x992eff74u, 0x3a6f6eabu, 0xf4f8fd37u, 0xa812dc60u, 0xa1ebddf8u, 0x991be14cu, 0xdb6e6b0du,
        0xc67b5510u, 0x6d672c37u, 0x2765d43bu, 0xdcd0e804u, 0xf1290dc7u, 0xcc00ffa3u, 0xb5390f92u, 0x690fed0bu,
        0x667b9ffbu, 0xcedb7d9cu, 0xa091cf0bu, 0xd9155ea3u, 0xbb132f88u, 0x515bad24u, 0x7b9479bfu, 0x763bd6ebu,
        0x37392eb3u, 0xcc115979u, 0x8026e297u, 0xf42e312du, 0x6842ada7u, 0xc66a2b3bu, 0x12754cccu, 0x782ef11cu,
        0x6a124237u, 0xb79251e7u, 0x06a1bbe6u, 0x4bfb6350u, 0x1a6b1018u, 0x11caedfau, 0x3d25bdd8u, 0xe2e1c3c9u,
        0x44421659u, 0x0a121386u, 0xd90cec6eu, 0xd5abea2au, 0x64af674eu, 0xda86a85fu, 0xbebfe988u, 0x64e4c3feu,
        0x9dbc8057u, 0xf0f7c086u, 0x60787bf8u, 0x6003604du, 0xd1fd8346u, 0xf6381fb0u, 0x7745ae04u, 0xd736fcccu,
        0x83426b33u, 0xf01eab71u, 0xb0804187u, 0x3c005e5fu, 0x77a057beu, 0xbde8ae24u, 0x55464299u, 0xbf582e61u,
        0x4e58f48fu, 0xf2ddfda2u, 0xf474ef38u, 0x8789bdc2u, 0x5366f9c3u, 0xc8b38e74u, 0xb475f255u, 0x46fcd9b9u,
        0x7aeb2661u, 0x8b1ddf84u, 0x846a0e79u, 0x915f95e2u, 0x466e598eu, 0x20b45770u, 0x8cd55591u, 0xc902de4cu,
        0xb90bace1u, 0xbb8205d0u, 0x11a86248u, 0x7574a99eu, 0xb77f19b6u, 0xe0a9dc09u, 0x662d09a1u, 0xc4324633u,
        0xe85a1f02u, 0x09f0be8cu, 0x4a99a025u, 0x1d6efe10u, 0x1ab93d1du, 0x0ba5a4dfu, 0xa186f20fu, 0x2868f169u,
        0xdcb7da83u, 0x573906feu, 0xa1e2ce9bu, 0x4fcd7f52u, 0x50115e01u, 0xa70683fau, 0xa002b5c4u, 0x0de6d027u,
        0x9af88c27u, 0x773f8641u, 0xc3604c06u, 0x61a806b5u, 0xf0177a28u, 0xc0f586e0u, 0x006058aau, 0x30dc7d62u,
        0x11e69ed7u, 0x2338ea63u, 0x53c2dd94u, 0xc2c21634u, 0xbbcbee56u, 0x90bcb6deu, 0xebfc7da1u, 0xce591d76u,
        0x6f05e409u, 0x4b7c0188u, 0x39720a3du, 0x7c927c24u, 0x86e3725fu, 0x724d9db9u, 0x1ac15bb4u, 0xd39eb8fcu,
        0xed545578u, 0x08fca5b5u, 0xd83d7cd3u, 0x4dad0fc4u, 0x1e50ef5eu, 0xb161e6f8u, 0xa28514d9u, 0x6c51133cu,
        0x6fd5c7e7u, 0x56e14ec4u, 0x362abfceu, 0xddc6c837u, 0xd79a3234u, 0x92638212u, 0x670efa8eu, 0x406000e0u
    },
    {
        0x3a39ce37u, 0xd3faf5cfu, 0xabc27737u, 0x5ac52d1bu, 0x5cb0679eu, 0x4fa33742u, 0xd3822740u, 0x99bc9bbeu,
        0xd5118e9du, 0xbf0f7315u, 0xd62d1c7eu, 0xc700c47bu, 0xb78c1b6bu, 0x21a19045u, 0xb26eb1beu, 0x6a366eb4u,
        0x5748ab2fu, 0xbc946e79u, 0xc6a376d2u, 0x6549c2c8u, 0x530ff8eeu, 0x468dde7du, 0xd5730a1du, 0x4cd04dc6u,
        0x2939bbdbu, 0xa9ba4650u, 0xac9526e8u, 0xbe5ee304u, 0xa1fad5f0u, 0x6a2d519au, 0x63ef8ce2u, 0x9a86ee22u,
        0xc089c2b8u, 0x43242ef6u, 0xa51e03aau, 0x9cf2d0a4u, 0x83c061bau, 0x9be96a4du, 0x8fe51550u, 0xba645bd6u,
        0x2826a2f9u, 0xa73a3ae1u, 0x4ba99586u, 0xef5562e9u, 0xc72fefd3u, 0xf752f7dau, 0x3f046f69u, 0x77fa0a59u,
        0x80e4a915u, 0x87b08601u, 0x9b09e6adu, 0x3b3ee593u, 0xe990fd5au, 0x9e34d797u, 0x2cf0b7d9u, 0x022b8b51u,
        0x96d5ac3au, 0x017da67du, 0xd1cf3ed6u, 0x7c7d2d28u, 0x1f9f25cfu, 0xadf2b89bu, 0x5ad6b472u, 0x5a88f54cu,
        0xe029ac71u, 0xe019a5e6u, 0x47b0acfdu, 0xed93fa9bu, 0xe8d3c48du, 0x283b57ccu, 0xf8d56629u, 0x79132e28u,
        0x785f0191u, 0xed756055u, 0xf7960e44u, 0xe3d35e8cu, 0x15056dd4u, 0x88f46dbau, 0x03a16125u, 0x0564f0bdu,
        0xc3eb9e15u, 0x3c9057a2u, 0x97271aecu, 0xa93a072au, 0x1b3f6d9bu, 0x1e6321f5u, 0xf59c66fbu, 0x26dcf319u,
        0x7533d928u, 0xb155fdf5u, 0x03563482u, 0x8aba3cbbu, 0x28517711u, 0xc20ad9f8u, 0xabcc5167u, 0xccad925fu,
        0x4de81751u, 0x3830dc8eu, 0x379d5862u, 0x9320f991u, 0xea7a90c2u, 0xfb3e7bceu, 0x5121ce64u, 0x774fbe32u,
        0xa8b6e37eu, 0xc3293d46u, 0x48de5369u, 0x6413e680u, 0xa2ae0810u, 0xdd6db224u, 0x69852dfdu, 0x09072166u,
        0xb39a460au, 0x6445c0ddu, 0x586cdecfu, 0x1c20c8aeu, 0x5bbef7ddu, 0x1b588d40u, 0xccd2017fu, 0x6bb4e3bbu,
        0xdda26a7eu, 0x3a59ff45u, 0x3e350a44u, 0xbcb4cdd5u, 0x72eacea8u, 0xfa6484bbu, 0x8d6612aeu, 0xbf3c6f47u,
        0xd29be463u, 0x542f5d9eu, 0xaec2771bu, 0xf64e6370u, 0x740e0d8du, 0xe75b1357u, 0xf8721671u, 0xaf537d5du,
        0x4040cb08u, 0x4eb4e2ccu, 0x34d2466au, 0x0115af84u, 0xe1b00428u, 0x95983a1du, 0x06b89fb4u, 0xce6ea048u,
        0x6f3f3b82u, 0x3520ab82u, 0x011a1d4bu, 0x277227f8u, 0x611560b1u, 0xe7933fdcu, 0xbb3a792bu, 0x344525bdu,
        0xa08839e1u, 0x51ce794bu, 0x2f32c9b7u, 0xa01fbac9u, 0xe01cc87eu, 0xbcc7d1f6u, 0xcf0111c3u, 0xa1e8aac7u,
        0x1a908749u, 0xd44fbd9au, 0xd0dadecbu, 0xd50ada38u, 0x0339c32au, 0xc6913667u, 0x8df9317cu, 0xe0b12b4fu,
        0xf79e59b7u, 0x43f5bb3au, 0xf2d519ffu, 0x27d9459cu, 0xbf97222cu, 0x15e6fc2au, 0x0f91fc71u, 0x9b941525u,
        0xfae59361u, 0xceb69cebu, 0xc2a86459u, 0x12baa8d1u, 0xb6c1075eu, 0xe3056a0cu, 0x10d25065u, 0xcb03a442u,
        0xe0ec6e0eu, 0x1698db3bu, 0x4c98a0beu, 0x3278e964u, 0x9f1f9532u, 0xe0d392dfu, 0xd3a0342bu, 0x8971f21eu,
        0x1b0a7441u, 0x4ba3348cu, 0xc5be7120u, 0xc37632d8u, 0xdf359f8du, 0x9b992f2eu, 0xe60b6f47u, 0x0fe3f11du,
        0xe54cda54u, 0x1edad891u, 0xce6279cfu, 0xcd3e7e6fu, 0x1618b166u, 0xfd2c1d05u, 0x848fd2c5u, 0xf6fb2299u,
        0xf523f357u, 0xa6327623u, 0x93a83531u, 0x56cccd02u, 0xacf08162u, 0x5a75ebb5u, 0x6e163697u, 0x88d273ccu,
        0xde966292u, 0x81b949d0u, 0x4c50901bu, 0x71c65614u, 0xe6c6c7bdu, 0x327a140au, 0x45e1d006u, 0xc3f27b9au,
        0xc9aa53fdu, 0x62a80f00u, 0xbb25bfe2u, 0x35bdd2f6u, 0x71126905u, 0xb2040222u, 0xb6cbcf7cu, 0xcd769c2bu,
        0x53113ec0u, 0x1640e3d3u, 0x38abbd60u, 0x2547adf0u, 0xba38209cu, 0xf746ce76u, 0x77afa1c5u, 0x20756060u,
        0x85cbfe4eu, 0x8ae88dd8u, 0x7aaaf9b0u, 0x4cf9aa7eu, 0x1948c25cu, 0x02fb8a8cu, 0x01c36ae4u, 0xd6ebe1f9u,
        0x90d4f869u, 0xa65cdea0u, 0x3f09252du, 0xc208e69fu, 0xb74e6132u, 0xce77e25bu, 0x578fdfe3u, 0x3ac372e6u
    }
};

struct BlowfishState {
    uint32_t P[18];
    uint32_t S[4][256];

    void init() noexcept {
        std::memcpy(P, kOrigP, sizeof(P));
        std::memcpy(S, kOrigS, sizeof(S));
    }

    uint32_t f(uint32_t x) const noexcept {
        return ((S[0][(x >> 24) & 0xFFu] + S[1][(x >> 16) & 0xFFu]) ^ S[2][(x >> 8) & 0xFFu]) + S[3][x & 0xFFu];
    }

    void encipher(uint32_t& xl, uint32_t& xr) const noexcept {
        uint32_t l = xl, r = xr;
        for (int i = 0; i < 16; i += 2) {
            l ^= P[i];     r ^= f(l);
            r ^= P[i + 1]; l ^= f(r);
        }
        xl = r ^ P[17];
        xr = l ^ P[16];
    }

    static uint32_t streamWord(const uint8_t* data, size_t len, size_t& off) noexcept {
        uint32_t w = 0;
        for (int i = 0; i < 4; ++i) {
            w = (w << 8) | data[off];
            off = (off + 1) % len;
        }
        return w;
    }

    void expandKey(const uint8_t* salt, size_t saltLen, const uint8_t* key, size_t keyLen) noexcept {
        size_t kOff = 0, sOff = 0;
        for (int i = 0; i < 18; ++i) P[i] ^= streamWord(key, keyLen, kOff);
        uint32_t lr[2] = {0, 0};
        for (int i = 0; i < 18; i += 2) {
            lr[0] ^= streamWord(salt, saltLen, sOff);
            lr[1] ^= streamWord(salt, saltLen, sOff);
            encipher(lr[0], lr[1]);
            P[i] = lr[0]; P[i + 1] = lr[1];
        }
        for (int j = 0; j < 4; ++j) {
            for (int i = 0; i < 256; i += 2) {
                lr[0] ^= streamWord(salt, saltLen, sOff);
                lr[1] ^= streamWord(salt, saltLen, sOff);
                encipher(lr[0], lr[1]);
                S[j][i] = lr[0]; S[j][i + 1] = lr[1];
            }
        }
    }

    void expandKeyNoSalt(const uint8_t* data, size_t len) noexcept {
        size_t off = 0;
        for (int i = 0; i < 18; ++i) P[i] ^= streamWord(data, len, off);
        uint32_t lr[2] = {0, 0};
        for (int i = 0; i < 18; i += 2) {
            encipher(lr[0], lr[1]);
            P[i] = lr[0]; P[i + 1] = lr[1];
        }
        for (int j = 0; j < 4; ++j) {
            for (int i = 0; i < 256; i += 2) {
                encipher(lr[0], lr[1]);
                S[j][i] = lr[0]; S[j][i + 1] = lr[1];
            }
        }
    }
};

inline std::string encodeBcryptBase64(const uint8_t* data, size_t len) {
    std::string out;
    size_t i = 0;
    while (i < len) {
        uint32_t c1 = data[i++];
        out.push_back(kBcryptAlpha[(c1 >> 2) & 0x3Fu]);
        c1 = (c1 & 0x03u) << 4;
        if (i >= len) { out.push_back(kBcryptAlpha[c1]); break; }
        uint32_t c2 = data[i++];
        c1 |= (c2 >> 4) & 0x0Fu;
        out.push_back(kBcryptAlpha[c1]);
        c1 = (c2 & 0x0Fu) << 2;
        if (i >= len) { out.push_back(kBcryptAlpha[c1]); break; }
        c2 = data[i++];
        c1 |= (c2 >> 6) & 0x03u;
        out.push_back(kBcryptAlpha[c1]);
        out.push_back(kBcryptAlpha[c2 & 0x3Fu]);
    }
    return out;
}

inline bool decodeBcryptBase64(std::string_view s, uint8_t* out, size_t maxLen) noexcept {
    auto dec = [](char c) -> int {
        for (int i = 0; i < 64; ++i) {
            if (kBcryptAlpha[i] == c) return i;
        }
        return -1;
    };
    size_t idx = 0, outIdx = 0;
    while (idx + 1 < s.size() && outIdx < maxLen) {
        const int c1 = dec(s[idx++]);
        const int c2 = dec(s[idx++]);
        if (c1 < 0 || c2 < 0) return false;
        out[outIdx++] = static_cast<uint8_t>((c1 << 2) | ((c2 & 0x30) >> 4));
        if (idx >= s.size() || outIdx >= maxLen) break;
        const int c3 = dec(s[idx++]);
        if (c3 < 0) return false;
        out[outIdx++] = static_cast<uint8_t>(((c2 & 0x0F) << 4) | ((c3 & 0x3C) >> 2));
        if (idx >= s.size() || outIdx >= maxLen) break;
        const int c4 = dec(s[idx++]);
        if (c4 < 0) return false;
        out[outIdx++] = static_cast<uint8_t>(((c3 & 0x03) << 6) | c4);
    }
    return outIdx == maxLen;
}

inline std::string hashWithSalt(std::string_view password, int cost, const uint8_t salt[16]) {
    cost = std::clamp(cost, 4, 16);
    std::vector<uint8_t> key(password.begin(), password.end());
    if (key.size() > 72) key.resize(72);
    key.push_back(0); // bcrypt NUL-terminates the key

    BlowfishState st;
    st.init();
    st.expandKey(salt, 16, key.data(), key.size());
    const uint64_t rounds = 1ULL << static_cast<unsigned>(cost);
    for (uint64_t r = 0; r < rounds; ++r) {
        st.expandKeyNoSalt(key.data(), key.size());
        st.expandKeyNoSalt(salt, 16);
    }

    uint32_t cdata[6] = {
        0x4f727068u, 0x65616e42u, 0x65686f6cu,
        0x64657253u, 0x63727944u, 0x6f756274u
    };
    for (int r = 0; r < 64; ++r) {
        st.encipher(cdata[0], cdata[1]);
        st.encipher(cdata[2], cdata[3]);
        st.encipher(cdata[4], cdata[5]);
    }
    uint8_t hashBytes[24]{};
    for (int i = 0; i < 6; ++i) {
        hashBytes[i * 4]     = static_cast<uint8_t>((cdata[i] >> 24) & 0xFFu);
        hashBytes[i * 4 + 1] = static_cast<uint8_t>((cdata[i] >> 16) & 0xFFu);
        hashBytes[i * 4 + 2] = static_cast<uint8_t>((cdata[i] >> 8) & 0xFFu);
        hashBytes[i * 4 + 3] = static_cast<uint8_t>(cdata[i] & 0xFFu);
    }

    std::string out = "$2b$";
    out.push_back(static_cast<char>('0' + (cost / 10)));
    out.push_back(static_cast<char>('0' + (cost % 10)));
    out.push_back('$');
    out += encodeBcryptBase64(salt, 16);
    out += encodeBcryptBase64(hashBytes, 23);
    detail::secureZero(key.data(), key.size());
    detail::secureZero(&st, sizeof(st));
    detail::secureZero(hashBytes, sizeof(hashBytes));
    detail::secureZero(cdata, sizeof(cdata));
    return out;
}

} // namespace bcrypt_detail

inline std::string bcryptHash(std::string_view password, int cost = 10) {
#ifdef KINET_HAVE_LIBCRYPT
    uint8_t salt[16]{};
#ifdef KINET_HAVE_LIBSODIUM
    if (sodium_init() < 0) {}
    randombytes_buf(salt, sizeof(salt));
#else
    detail::fillRandomBytes(salt, sizeof(salt));
#endif
    char saltBuf[CRYPT_GENSALT_OUTPUT_SIZE]{};
    const int clamped = std::clamp(cost, 4, 16);
    if (!crypt_gensalt_rn("$2b$", static_cast<unsigned long>(clamped),
                          reinterpret_cast<const char*>(salt), static_cast<int>(sizeof(salt)),
                          saltBuf, static_cast<int>(sizeof(saltBuf)))) {
        detail::secureZero(salt, sizeof(salt));
        return {};
    }
    detail::secureZero(salt, sizeof(salt));
    struct crypt_data cdata{};
    std::string pw(password);
    const char* res = crypt_r(pw.c_str(), saltBuf, &cdata);
    std::string out = res ? std::string(res) : std::string{};
    detail::secureZero(pw.data(), pw.size());
    detail::secureZero(&cdata, sizeof(cdata));
    detail::secureZero(saltBuf, sizeof(saltBuf));
    return out;
#else
    uint8_t salt[16]{};
    detail::fillRandomBytes(salt, sizeof(salt));
    std::string out = bcrypt_detail::hashWithSalt(password, cost, salt);
    detail::secureZero(salt, sizeof(salt));
    return out;
#endif
}

inline bool bcryptVerify(std::string_view password, std::string_view hash) {
#ifdef KINET_HAVE_LIBCRYPT
    if (hash.size() != 60) return false;
    if (!hash.starts_with("$2b$") && !hash.starts_with("$2a$") && !hash.starts_with("$2y$")) return false;
    struct crypt_data cdata{};
    std::string pw(password);
    std::string h(hash);
    const char* res = crypt_r(pw.c_str(), h.c_str(), &cdata);
    const bool ok = res && constantTimeEquals(std::string_view(res), hash);
    detail::secureZero(pw.data(), pw.size());
    detail::secureZero(&cdata, sizeof(cdata));
    return ok;
#else
    if (hash.size() != 60) return false;
    if (!hash.starts_with("$2b$") && !hash.starts_with("$2a$") && !hash.starts_with("$2y$")) return false;
    if (hash[6] != '$') return false;
    if (hash[4] < '0' || hash[4] > '9' || hash[5] < '0' || hash[5] > '9') return false;
    const int cost = (hash[4] - '0') * 10 + (hash[5] - '0');
    if (cost < 4 || cost > 16) return false;
    uint8_t salt[16]{};
    if (!bcrypt_detail::decodeBcryptBase64(hash.substr(7, 22), salt, 16)) {
        detail::secureZero(salt, sizeof(salt));
        return false;
    }
    std::string computed = bcrypt_detail::hashWithSalt(password, cost, salt);
    detail::secureZero(salt, sizeof(salt));
    const bool ok = (computed.size() == 60) && constantTimeEquals(computed.substr(7), hash.substr(7));
    detail::secureZero(computed.data(), computed.size());
    return ok;
#endif
}

} // namespace kinet::vm::crypto
