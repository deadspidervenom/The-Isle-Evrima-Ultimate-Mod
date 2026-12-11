#pragma once
// ─────────────────────────────────────────────────────────────────────────────
//
//
// Header-only on purpose (no new .cpp → nothing to add to the .vcxproj, no new libs to link).
//
// The ETUM server hosts skin screenshots itself, over the existing companion TCP protocol — there is no HTTP
// server in the mod and this adds none. An admin uploads an image in base64 chunks; the server verifies it is
// really an image (magic bytes, not the file name), names the file after the SHA-256 of its CONTENT, stores it
// under  <skins>\Screenshots\<sha256>.<ext>  and hands back the reference  etum:<sha256>.<ext>  which is what a
// preset's screenshot field then holds. Clients fetch a reference in chunks and cache it forever: the name is the
// content hash, so a cached copy can never be stale.
//
// Nothing here touches Windows or the game, so the pure helpers are unit-testable anywhere.
// ─────────────────────────────────────────────────────────────────────────────
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <chrono>

namespace ETUM { namespace companion { namespace skinimg {

// Largest accepted image after decoding. companion.ini [skins] screenshot_max_image_bytes sets it.
inline size_t kMaxImageBytes   = 4u * 1024u * 1024u;
constexpr size_t kMaxChunkRawBytes = 36u * 1024u;          // raw bytes per chunk (48 KB as base64 — inside the 64 KB line limit)
// Sanity bound on an upload's declared chunk count.
inline int    MaxChunks()      { return (int)(kMaxImageBytes / 1024u) + 8; }

// ── SHA-256 (public-domain style, straight from FIPS 180-4) ─────────────────
inline std::string Sha256Hex(const std::string& data)
{
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    std::string msg = data;
    const uint64_t bitLen = (uint64_t)data.size() * 8ull;
    msg.push_back((char)0x80);
    while (msg.size() % 64 != 56) msg.push_back((char)0);
    for (int i = 7; i >= 0; --i) msg.push_back((char)((bitLen >> (i * 8)) & 0xFF));
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)(uint8_t)msg[off + i * 4] << 24) | ((uint32_t)(uint8_t)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)(uint8_t)msg[off + i * 4 + 2] << 8) | (uint32_t)(uint8_t)msg[off + i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 8; ++i)
        for (int s = 28; s >= 0; s -= 4) out.push_back(hex[(h[i] >> s) & 0xF]);
    return out;
}

// ── Base64 ───────────────────────────────────────────────────────────────────
inline std::string Base64Encode(const std::string& in)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
        out.push_back(t[(v >> 18) & 63]); out.push_back(t[(v >> 12) & 63]); out.push_back(t[(v >> 6) & 63]); out.push_back(t[v & 63]);
    }
    if (i + 1 == in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16);
        out.push_back(t[(v >> 18) & 63]); out.push_back(t[(v >> 12) & 63]); out += "==";
    } else if (i + 2 == in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        out.push_back(t[(v >> 18) & 63]); out.push_back(t[(v >> 12) & 63]); out.push_back(t[(v >> 6) & 63]); out.push_back('=');
    }
    return out;
}

// Strict: standard alphabet, '=' padding only at the end, no whitespace. Returns false on anything else.
inline bool Base64Decode(const std::string& in, std::string& out)
{
    out.clear();
    if (in.size() % 4 != 0) return false;
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        const bool last = (i + 4 == in.size());
        int a = val(in[i]), b = val(in[i + 1]);
        if (a < 0 || b < 0) return false;
        char c2 = in[i + 2], c3 = in[i + 3];
        if (c2 == '=') {
            if (!last || c3 != '=') return false;
            out.push_back((char)((a << 2) | (b >> 4)));
            if ((b & 0x0F) != 0) return false;      // canonical padding bits
        } else {
            int c = val(c2);
            if (c < 0) return false;
            if (c3 == '=') {
                if (!last) return false;
                out.push_back((char)((a << 2) | (b >> 4)));
                out.push_back((char)(((b & 15) << 4) | (c >> 2)));
                if ((c & 0x03) != 0) return false;
            } else {
                int d = val(c3);
                if (d < 0) return false;
                out.push_back((char)((a << 2) | (b >> 4)));
                out.push_back((char)(((b & 15) << 4) | (c >> 2)));
                out.push_back((char)(((c & 3) << 6) | d));
            }
        }
    }
    return true;
}

// ── What is this file really? (by magic bytes — never trust a client-supplied extension) ─────
inline std::string DetectImageExt(const std::string& b)
{
    auto at = [&](size_t i) -> unsigned { return i < b.size() ? (unsigned)(uint8_t)b[i] : 0x100u; };
    if (b.size() >= 8 && at(0) == 0x89 && at(1) == 'P' && at(2) == 'N' && at(3) == 'G' && at(4) == 0x0D && at(5) == 0x0A && at(6) == 0x1A && at(7) == 0x0A) return "png";
    if (b.size() >= 3 && at(0) == 0xFF && at(1) == 0xD8 && at(2) == 0xFF) return "jpg";
    if (b.size() >= 6 && at(0) == 'G' && at(1) == 'I' && at(2) == 'F' && at(3) == '8' && (at(4) == '7' || at(4) == '9') && at(5) == 'a') return "gif";
    if (b.size() >= 12 && at(0) == 'R' && at(1) == 'I' && at(2) == 'F' && at(3) == 'F' && at(8) == 'W' && at(9) == 'E' && at(10) == 'B' && at(11) == 'P') return "webp";
    return "";
}

// ── References: "etum:" + 64 lowercase hex + "." + ext ───────────────────────────────────────
inline bool IsSelfHostedRef(const std::string& s) { return s.compare(0, 5, "etum:") == 0; }

// Strictly validates a reference and splits it. Nothing but [0-9a-f]{64} and a known extension survives, so a
// reference can never contain a path separator or "..": it is safe to join onto a directory.
inline bool ParseRef(const std::string& ref, std::string& hashOut, std::string& extOut)
{
    if (ref.size() < 5 + 64 + 2 || ref.compare(0, 5, "etum:") != 0) return false;
    const std::string hash = ref.substr(5, 64);
    for (char c : hash) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    if (ref[5 + 64] != '.') return false;
    const std::string ext = ref.substr(5 + 64 + 1);
    if (ext != "png" && ext != "jpg" && ext != "gif" && ext != "webp") return false;
    hashOut = hash; extOut = ext;
    return true;
}

// ── Chunked-upload assembly (global, small, expiring) ────────────────────────────────────────
struct UploadState {
    std::string steamId;
    std::string data;
    int         nextIndex = 0;
    int         total = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};

class UploadAssembler {
public:
    enum class Result { Ok, Complete, BadRequest, TooLarge, OutOfOrder, TooManyUploads };

    // One call per chunk. On Complete, `fileBytes` holds the whole reassembled image.
    Result Add(const std::string& steamId, const std::string& uploadId, int index, int total,
               const std::string& rawChunk, std::string& fileBytes)
    {
        if (uploadId.empty() || uploadId.size() > 64 || total < 1 || total > MaxChunks() || index < 0 || index >= total) return Result::BadRequest;
        if (rawChunk.empty() || rawChunk.size() > kMaxChunkRawBytes) return Result::BadRequest;
        std::lock_guard<std::mutex> lk(m_);
        Purge();
        const std::string key = steamId + "|" + uploadId;
        return AddLocked(key, steamId, index, total, rawChunk, fileBytes);
    }

private:
    // (split out only so Add() reads top-to-bottom; both run under the lock)
    Result AddLocked(const std::string& key, const std::string& steamId, int index, int total,
                     const std::string& rawChunk, std::string& fileBytes)
    {
        auto it = uploads_.find(key);
        if (index == 0) {
            if (it == uploads_.end()) {
                if (uploads_.size() >= 8) return Result::TooManyUploads;
                it = uploads_.emplace(key, UploadState{}).first;
            }
            it->second = UploadState{};
            it->second.steamId = steamId;
            it->second.total = total;
        } else if (it == uploads_.end() || it->second.total != total) {
            return Result::OutOfOrder;
        }
        UploadState& st = it->second;
        if (index != st.nextIndex) { uploads_.erase(it); return Result::OutOfOrder; }
        if (st.data.size() + rawChunk.size() > kMaxImageBytes) { uploads_.erase(it); return Result::TooLarge; }
        st.data += rawChunk;
        st.nextIndex++;
        st.last = std::chrono::steady_clock::now();
        if (st.nextIndex == st.total) { fileBytes = std::move(st.data); uploads_.erase(it); return Result::Complete; }
        return Result::Ok;
    }
    void Purge()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = uploads_.begin(); it != uploads_.end();)
            it = (now - it->second.last > std::chrono::minutes(5)) ? uploads_.erase(it) : std::next(it);
    }
    std::mutex m_;
    std::map<std::string, UploadState> uploads_;
};

inline UploadAssembler& Assembler() { static UploadAssembler a; return a; }

}}} // namespace ETUM::companion::skinimg
