// ============================================================
// PURPOSE: Hand-rolled Ice client (see mod_ice_client.h).
//
//          A working hand-rolled Ice client. Verified end to end against a
//          live Mumble 1.5.857: framing, requests, replies, operation
//          modes, parameters, proxies, structs, and both directions of
//          channel state.
//
//          The SDK cannot be vendored: Ice ships GPL-2.0-only, which is
//          incompatible with this project's AGPL-3.0. That is checked, not
//          assumed —.
//
//          host_publish and obfuscation are wired and real (both call real
//          methods on this client). group_channels' creation AND removal
//          paths are both real now: creation via addChannel below, removal
//          gated on isChannelEmpty (a Server::getUsers() occupancy check)
//          so a channel a real Mumble user is still sitting in never gets
//          torn out from under them.
//
// Reference notes:
//   This project does NOT link the ZeroC Ice SDK. Ice ships
//           GPL-2.0-only; this project is AGPL-3.0; the two are mutually
//           incompatible (checked against the actual published SPDX). Every call in this file
//           speaks the Ice wire protocol directly instead. Framing through
//           channel struct read/write are live-verified against a real
//           Mumble 1.5.857 server; addChannel/removeChannel are encoded
//           the same way but not yet live-verified — see their comments
//           below before assuming they work.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// WinSock2.h MUST precede Windows.h — including Windows.h first pulls in the
// ancient winsock.h and every socket symbol below then collides. This is the
// same include order mod_tcp_server.cpp and mod_rcon_client.cpp use.
#include <WinSock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <chrono>
#include <vector>
#include <string>
#include <algorithm>  // std::find — isChannelEmpty
#include <random>     // GenerateRandomPassword — createChannelFromTemplate
#include <cstdio>   // _snprintf_s
#include <cstring>  // memcpy — Reader::f32()

#pragma comment(lib, "Ws2_32.lib")

#include "mod_ice_client.h"
#include "mod_config.h"
#include "mod_logger.h"

namespace ETUM {
    // Declared here (namespace ETUM, NOT ETUM::ice) so this resolves to the
    // same ETUM::g_cfg every other .cpp in this project references — a
    // nested `namespace ETUM::ice { extern InjConfig g_cfg; }` would instead
    // declare a distinct, never-defined ETUM::ice::g_cfg symbol.
    extern InjConfig g_cfg;
}

namespace ETUM::ice {

IceClient g_iceClient;

bool IceClient::start()
{
    if (!g_cfg.iceAutoConnect && g_cfg.iceHost.empty()) {
        LOG_DIAG("[IceClient] Disabled — iceAutoConnect=false and ice_host is blank "
            "(the documented 'disable Ice' condition). Not starting.");
        return false;
    }

    if (m_running.exchange(true)) return true; // already running

    m_thread = std::thread(&IceClient::threadFunc, this);
    LOG_BASIC("[IceClient] Started — connecting to %s:%d.",
        resolveIceHost().c_str(), g_cfg.icePort);
    return true;
}

void IceClient::stop()
{
    if (!m_running.exchange(false)) return;
    if (m_thread.joinable()) m_thread.join();
    m_state.store(IceConnState::Disconnected, std::memory_order_relaxed);
}

void IceClient::onConnected(OnConnectedCallback cb)
{
    std::lock_guard<std::mutex> lk(m_callbackMtx);
    m_onConnectedCallbacks.push_back(std::move(cb));
}

std::string IceClient::resolveIceHost() const
{
    // priority order:
    if (!g_cfg.iceHost.empty()) return g_cfg.iceHost;
    if (!g_cfg.serverExternalIp.empty()) return g_cfg.serverExternalIp;
    return "127.0.0.1";
}

// ── Ice wire protocol: framing only, deliberately ─────────────────────────
//
// MILESTONE 1 of the hand-rolled Ice client: connect, complete the
// handshake, and prove the framing is right. Nothing is marshalled yet and
// no operation is invoked.
//
// WHY STOP HERE. The SDK cannot be vendored — Ice ships GPL-2.0-only, which
// is incompatible with this project's AGPL-3.0 (checked).
// So the protocol has to be written by hand, and the
// protocol details below are reconstructed rather than taken from a spec
// this code was checked against.
//
// This session has already spent six hooks and two full implementations on
// code that was written before anything confirmed the assumption underneath
// it. Framing first, marshalling only once a real server has answered, is
// the cheap version of that lesson.
//
// ── The handshake, and what to expect ─────────────────────────────────────
// On connect, an Ice server sends a ValidateConnection message unprompted.
// It is a bare 14-byte header with no body, which makes it an ideal probe:
// if the bytes below parse, the framing is right; if they don't, everything
// built on top would have been wrong.
//
//   offset size  field
//   0      4     magic 'I','c','e','P'
//   4      1     protocol major   (expect 1)
//   5      1     protocol minor   (expect 0)
//   6      1     encoding major   (expect 1)
//   7      1     encoding minor   (expect 0 or 1)
//   8      1     message type     (2 = ValidateConnection)
//   9      1     compression flag
//   10     4     total size, little-endian, INCLUDING this header (so 14)
//
// Message types: 0 Request, 1 BatchRequest, 2 Reply, 3 ValidateConnection,
// 4 CloseConnection. Ice is little-endian on the wire for these fields.
//
// VERIFIED against a live Mumble server:
//   49 63 65 50 | proto 1.0 | enc 1.0 | type 3 | comp 0 | size 14
// Magic, protocol version, encoding version and size all matched. Encoding
// is 1.0, which is what the encapsulation below is written for.
namespace {

// Was 2. A live server sent type 3, and the message-type list in the
// comment above this block already said 3 — the constant contradicted the
// documentation sitting directly above it. Confirmed against a real Mumble
// server: 49 63 65 50 | proto 1.0 | enc 1.0 | type 3 | comp 0 | size 14.
constexpr uint8_t kMsgRequest            = 0;
constexpr uint8_t kMsgReply              = 2;
constexpr uint8_t kMsgValidateConnection = 3;
constexpr size_t  kIceHeaderSize         = 14;

// Blocking connect with a timeout, so a wrong host doesn't hang the
// reconnect loop for the OS default (~20s+).
// Why the connect failed matters more than that it failed. The two common
// outcomes point at completely different problems and different people:
//
//   WSAECONNREFUSED — the host is reachable and actively refused. NOTHING IS
//                     LISTENING on that port. Under a panel like AMP this is
//                     usually Mumble's ice= endpoint being bound to an
//                     address the host does not actually own (a public IP on
//                     a NAT'd container), so the bind failed and no socket
//                     was ever created. Check the Mumble server's own log
//                     for an Ice bind error at startup.
//   WSAETIMEDOUT /
//   select() expiry — no answer at all. A firewall is dropping the packets,
//                     or the host/route is wrong.
//
// Reporting them identically as "failed" sends you looking in the wrong
// place, so the caller gets the code and a plain-language reading of it.
const char* ConnectErrorMeaning(int wsaErr)
{
    switch (wsaErr) {
    case WSAECONNREFUSED: return "connection refused — the host answered but nothing is "
                                 "listening on that port (check Mumble's ice= endpoint "
                                 "actually bound; a bind to an IP the host doesn't own "
                                 "silently leaves Ice disabled)";
    case WSAETIMEDOUT:    return "timed out — no response at all, usually a firewall "
                                 "dropping the packets or a wrong host";
    case WSAEHOSTUNREACH: return "host unreachable — routing problem";
    case WSAENETUNREACH:  return "network unreachable — routing problem";
    case 0:               return "timed out waiting for the connect to complete";
    default:              return "see the Winsock error code";
    }
}

// ── Ice marshalling primitives (encoding 1.0) ─────────────────────────────
//
// MILESTONE 2. The header layout above is now verified against a live
// server, so these are written against something known rather than guessed.
// They are still reconstructed, which is why the first thing sent is
// ice_ping — see SendIcePing.
//
// SIZE ENCODING is the one rule that catches people out: sequence lengths,
// dictionary sizes and string lengths all use the same variable form —
// one byte when the value is under 255, otherwise the byte 255 followed by
// an int32. Getting this wrong produces a message the server reads as
// garbage rather than one it rejects cleanly.
//
// Everything multi-byte is little-endian.

void PutByte(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }

void PutInt32(std::vector<uint8_t>& b, int32_t v)
{
    b.push_back((uint8_t)( v        & 0xFF));
    b.push_back((uint8_t)((v >> 8)  & 0xFF));
    b.push_back((uint8_t)((v >> 16) & 0xFF));
    b.push_back((uint8_t)((v >> 24) & 0xFF));
}

void PutSize(std::vector<uint8_t>& b, size_t n)
{
    if (n < 255) { b.push_back((uint8_t)n); return; }
    b.push_back(255);
    PutInt32(b, (int32_t)n);
}

// Strings are size-prefixed UTF-8 with NO terminator. ASCII-only content
// here (identities, operation names, the secret), so the project's usual
// narrow strings pass through unchanged.
void PutString(std::vector<uint8_t>& b, const std::string& v)
{
    PutSize(b, v.size());
    b.insert(b.end(), v.begin(), v.end());
}

int32_t ReadInt32(const uint8_t* p)
{
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

bool SendAll(SOCKET s, const std::vector<uint8_t>& buf)
{
    size_t sent = 0;
    while (sent < buf.size()) {
        const int n = send(s, (const char*)buf.data() + sent, (int)(buf.size() - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

bool RecvExact(SOCKET s, uint8_t* out, size_t len)
{
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, (char*)out + got, (int)(len - got), 0);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

// Builds a complete Request message for an operation with NO parameters.
//
// Murmur authenticates via an Ice CONTEXT entry keyed "secret", matching
// icesecretread / icesecretwrite in mumble-server.ini — it is not a
// connection-level handshake, so it rides on every request.
// Ice OperationMode. NOT cosmetic — the server VALIDATES it against the
// slice declaration and rejects a mismatch outright:
//
//   ::Ice::MarshalException: unexpected operation mode.
//   expected = ::Ice::Idempotent received = ::Ice::Normal
//
// which a live Murmur returned for BOTH getVersion and setChannelState.
//
// Mode is a property of each operation and nothing else predicts it — in
// particular "reads are idempotent, writes are normal" is WRONG, and cost
// two round trips to learn. Murmur marks most of its interface idempotent,
// setChannelState included. Check the slice for each new operation rather
// than inferring from what it does.
constexpr uint8_t kModeNormal       = 0;
constexpr uint8_t kModeNonmutating  = 1;   // unused so far; listed for completeness
constexpr uint8_t kModeIdempotent   = 2;

std::vector<uint8_t> BuildRequest(int32_t requestId,
                                  const std::string& identityName,
                                  const std::string& identityCategory,
                                  const std::string& operation,
                                  uint8_t mode,
                                  const std::string& secret,
                                  const std::vector<uint8_t>& params)
{
    std::vector<uint8_t> body;

    PutInt32(body, requestId);

    // Identity: name then category. Murmur's entry point is "Meta" with an
    // empty category; the per-virtual-server objects use a category, which
    // is why this is no longer hardcoded — see ReadProxy.
    PutString(body, identityName);
    PutString(body, identityCategory);

    // Facet: a string SEQUENCE, empty for the default facet.
    PutSize(body, 0);

    PutString(body, operation);

    PutByte(body, mode);

    // Context: a dictionary. One entry when a secret is configured, none
    // otherwise — sending an empty "secret" would be a wrong answer rather
    // than no answer.
    if (secret.empty()) {
        PutSize(body, 0);
    } else {
        PutSize(body, 1);
        PutString(body, "secret");
        PutString(body, secret);
    }

    // Encapsulation holding the parameters. Its size INCLUDES its own 6
    // bytes, so an operation with no parameters sends exactly 6.
    PutInt32(body, (int32_t)(6 + params.size()));
    PutByte(body, 1);   // encoding major
    PutByte(body, 0);   // encoding minor — 1.0, as the live handshake reported
    body.insert(body.end(), params.begin(), params.end());

    std::vector<uint8_t> msg;
    msg.push_back('I'); msg.push_back('c'); msg.push_back('e'); msg.push_back('P');
    msg.push_back(1); msg.push_back(0);   // protocol 1.0
    msg.push_back(1); msg.push_back(0);   // encoding 1.0
    msg.push_back(kMsgRequest);
    msg.push_back(0);                     // not compressed
    PutInt32(msg, (int32_t)(kIceHeaderSize + body.size()));
    msg.insert(msg.end(), body.begin(), body.end());
    return msg;
}

// Sends ice_ping to the Meta object and reports what came back.
//
// ice_ping is deliberately the first thing sent: it takes no parameters and
// returns nothing, so it exercises the ENTIRE request path — header,
// identity, facet, operation, mode, context, encapsulation — while the
// reply is trivial to check. If the request encoding is wrong anywhere, the
// server will not answer with a clean Reply, and that is a far more useful
// signal than a malformed result from a real operation.
// ── Reply decoding (encoding 1.0) ─────────────────────────────────────────
//
// MILESTONE 3. ice_ping proved the REQUEST path but returns nothing, so
// nothing had yet read a value back off the wire. These are the mirror of
// the Put* helpers above, and follow the same variable size rule.
//
// Every reader is bounds-checked against the buffer end rather than
// trusting the length prefix: a malformed or truncated reply must produce a
// clean failure, not a read past the end of a heap buffer.
struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;

    bool need(size_t n) {
        if (!ok || (size_t)(end - p) < n) { ok = false; return false; }
        return true;
    }
    uint8_t byte() {
        if (!need(1)) return 0;
        return *p++;
    }
    int16_t i16() {
        if (!need(2)) return 0;
        const int16_t v = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
        p += 2;
        return v;
    }
    int32_t i32() {
        if (!need(4)) return 0;
        const int32_t v = ReadInt32(p);
        p += 4;
        return v;
    }
    // Ice `long` — 8-byte, little-endian, same as everything else here.
    // Needed for User::version2 in the getUsers() reply — see AddChannel/
    // RemoveChannel's neighbor, ReadUserSkippingToChannel.
    int64_t i64() {
        if (!need(8)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i);
        p += 8;
        return (int64_t)v;
    }
    // Ice `float` — 4-byte IEEE-754, little-endian. bit_cast avoids the
    // strict-aliasing UB a reinterpret_cast<float*> would risk here.
    float f32() {
        if (!need(4)) return 0.0f;
        uint32_t bits = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                        ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        p += 4;
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }
    size_t size() {
        const uint8_t first = byte();
        if (!ok) return 0;
        if (first < 255) return first;
        return (size_t)i32();
    }
    std::string str() {
        const size_t n = size();
        if (!ok || !need(n)) return {};
        std::string v((const char*)p, n);
        p += n;
        return v;
    }
};

// One request/reply round trip for an operation with no parameters.
// Returns the reply's parameter encapsulation payload (everything after the
// 6-byte encapsulation header), or false on any failure.
bool Invoke(SOCKET sock, int32_t requestId,
            const std::string& identity, const std::string& identityCategory,
            const std::string& operation, uint8_t mode, const std::string& secret,
            const std::vector<uint8_t>& params,
            std::vector<uint8_t>& outPayload, uint8_t& outStatus)
{
    outPayload.clear();
    outStatus = 0xFF;

    const std::vector<uint8_t> req = BuildRequest(requestId, identity, identityCategory, operation, mode, secret, params);
    if (!SendAll(sock, req)) {
        LOG_WARN("[IceClient] %hs: send failed (WSA %d).", operation.c_str(), WSAGetLastError());
        return false;
    }

    uint8_t hdr[kIceHeaderSize] = {};
    if (!RecvExact(sock, hdr, kIceHeaderSize)) {
        LOG_WARN("[IceClient] %hs: no reply header.", operation.c_str());
        return false;
    }
    const uint32_t total = (uint32_t)ReadInt32(hdr + 10);
    if (hdr[8] != kMsgReply || total < kIceHeaderSize) {
        LOG_WARN("[IceClient] %hs: unexpected reply type %u.", operation.c_str(), hdr[8]);
        return false;
    }

    std::vector<uint8_t> rest(total - kIceHeaderSize);
    if (!rest.empty() && !RecvExact(sock, rest.data(), rest.size())) {
        LOG_WARN("[IceClient] %hs: truncated reply body.", operation.c_str());
        return false;
    }

    Reader r{ rest.data(), rest.data() + rest.size() };
    r.i32();                       // requestId — already known
    outStatus = r.byte();
    if (!r.ok) return false;

    if (outStatus != 0) {
        // A failure reply is not empty, and throwing the body away turns a
        // diagnosable server-side exception into a bare number. What
        // follows the status byte depends on which status it is:
        //
        //   1        user exception — an encapsulation (needs the slice
        //            definition to decode, so it is only reported as such)
        //   2, 3, 4  identity (name, category), facet sequence, operation
        //            — i.e. exactly WHAT the server could not find
        //   5, 6, 7  a plain string: the server's own description of the
        //            exception it could not marshal. This is the one that
        //            actually explains itself.
        if (outStatus == 2 || outStatus == 3 || outStatus == 4) {
            const std::string name = r.str();
            const std::string cat  = r.str();
            const size_t facets    = r.size();
            for (size_t i = 0; i < facets && r.ok; ++i) r.str();
            const std::string op   = r.str();
            LOG_WARN("[IceClient] %hs failed (status %u): server could not find "
                "identity '%hs' (category '%hs'), operation '%hs'.",
                operation.c_str(), outStatus, name.c_str(), cat.c_str(), op.c_str());
        }
        else if (outStatus >= 5 && outStatus <= 7) {
            const std::string detail = r.str();
            LOG_WARN("[IceClient] %hs failed (status %u). Server said: %hs",
                operation.c_str(), outStatus,
                detail.empty() ? "(no description)" : detail.c_str());
        }
        else {
            LOG_WARN("[IceClient] %hs failed (status %u) — user exception; decoding it "
                "needs the slice definition.", operation.c_str(), outStatus);
        }
        return true;   // a status is still a valid answer
    }

    // Success replies carry a parameter encapsulation: size (including its
    // own 6 bytes) then the encoding version, then the payload.
    const int32_t encSize = r.i32();
    r.byte();                      // encoding major
    r.byte();                      // encoding minor
    if (!r.ok || encSize < 6) return false;

    const size_t payload = (size_t)encSize - 6;
    if (!r.need(payload)) {
        LOG_WARN("[IceClient] %hs: encapsulation claims %d bytes but the reply is shorter.",
            operation.c_str(), encSize);
        return false;
    }
    outPayload.assign(r.p, r.p + payload);
    return true;
}

// ── Proxy decoding ────────────────────────────────────────────────────────
//
// MILESTONE 4, and the fiddliest piece of the protocol. A proxy on the wire
// is:
//
//   identity name    string   — EMPTY name means a null proxy, and nothing
//                               else follows. Checking this first matters:
//                               reading on would consume the next value.
//   identity category string
//   facet            string sequence
//   mode             byte
//   secure           bool (byte)
//   endpoint count   size
//     if 0           adapter id string  (an INDIRECT proxy — the endpoints
//                                        are resolved via a locator)
//     else           that many endpoints, each: type (int16) then an
//                    encapsulation whose size includes its own 6 bytes
//
// THE ENDPOINTS ARE SKIPPED, DELIBERATELY. Invoking on an Ice object needs
// only its IDENTITY, because the identity travels in each request — and we
// already hold an open, working connection to the right process. Parsing
// TCP/SSL/opaque endpoint bodies would be a pile of code whose only output
// is an address we are already connected to. They are skipped correctly
// rather than ignored, so the read position stays right for the next proxy
// in a sequence.
struct IceProxy {
    bool        isNull = true;
    std::string name;
    std::string category;
    int         endpointCount = 0;
    std::string adapterId;    // set only for an indirect proxy
};

IceProxy ReadProxy(Reader& r)
{
    IceProxy px;
    px.name = r.str();
    if (!r.ok || px.name.empty()) return px;   // null proxy
    px.isNull = false;

    px.category = r.str();

    const size_t facets = r.size();
    for (size_t i = 0; i < facets && r.ok; ++i) r.str();

    r.byte();   // mode
    r.byte();   // secure

    const size_t endpoints = r.size();
    px.endpointCount = (int)endpoints;

    if (endpoints == 0) {
        px.adapterId = r.str();
        return px;
    }

    for (size_t i = 0; i < endpoints && r.ok; ++i) {
        r.i16();                          // endpoint type
        const int32_t encSize = r.i32();  // includes its own 6 bytes
        r.byte(); r.byte();               // encoding major/minor
        if (encSize < 6) { r.ok = false; break; }
        const size_t skip = (size_t)encSize - 6;
        if (!r.need(skip)) break;
        r.p += skip;
    }
    return px;
}


// ── Channel struct ────────────────────────────────────────────────────────
//
// MILESTONE 5. Two firsts at once: the first call that SENDS a parameter,
// and the first STRUCT decoded off the wire.
//
// Structs in encoding 1.0 are marshalled inline — no length prefix, no type
// tag, just the fields back to back in slice order. That makes them easy to
// read and unforgiving to get wrong: a missing or extra field doesn't
// error, it silently shifts everything after it. So this decodes the fields
// it expects and then reports how many bytes were LEFT OVER, which turns a
// silent misparse into a visible number.
//
// Expected layout (MumbleServer.ice / Murmur.ice `Channel`):
//   int          id
//   string       name
//   int          parent
//   IntList      links        (sequence<int>)
//   string       description
//   bool         temporary
//   int          position
//
// Mumble 1.5 may carry additional trailing fields. Any that exist will show
// up as leftover bytes rather than corrupting the fields above, because
// every one of them is read before the tail.
struct IceChannel {
    int32_t     id = 0;
    std::string name;
    int32_t     parent = 0;
    size_t      linkCount = 0;
    std::vector<int32_t> links;   // preserved so a write-back cannot drop them
    std::string description;
    bool        temporary = false;
    int32_t     position = 0;
};

// Server::getChannelState(int channelid) — channel 0 is always the root,
// which is the one publishes the server address into.
// Reads one channel's full state. Returns false on any failure; the
// server's own reason has already been logged by Invoke.
bool GetChannel(SOCKET sock, int32_t requestId, const std::string& secret,
                const std::string& serverName, const std::string& serverCategory,
                int32_t channelId, IceChannel& out, size_t& outLeftover)
{
    std::vector<uint8_t> params;
    PutInt32(params, channelId);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "getChannelState",
                kModeIdempotent, secret, params, payload, status)) return false;
    if (status != 0) return false;

    Reader r{ payload.data(), payload.data() + payload.size() };
    out = IceChannel{};
    out.id          = r.i32();
    out.name        = r.str();
    out.parent      = r.i32();
    out.linkCount   = r.size();
    out.links.clear();
    for (size_t i = 0; i < out.linkCount && r.ok; ++i) out.links.push_back(r.i32());
    out.description = r.str();
    out.temporary   = (r.byte() != 0);
    out.position    = r.i32();
    if (!r.ok) return false;

    outLeftover = (size_t)(r.end - r.p);
    return true;
}

// Encodes a Channel back onto the wire, in the same field order it was
// read in. Structs are inline with no length prefix, so this must mirror
// the reader exactly — the links sequence in particular has to be written
// back with its real contents, not as an empty list, or setChannelState
// would silently drop every channel link.
void PutChannel(std::vector<uint8_t>& b, const IceChannel& ch)
{
    PutInt32(b, ch.id);
    PutString(b, ch.name);
    PutInt32(b, ch.parent);
    PutSize(b, ch.links.size());
    for (int32_t l : ch.links) PutInt32(b, l);
    PutString(b, ch.description);
    PutByte(b, ch.temporary ? 1 : 0);
    PutInt32(b, ch.position);
}

// Server::setChannelState(Channel) — IDEMPOTENT, confirmed against a live
// server.
//
// This was sent as kModeNormal on the theory that "reads are
// idempotent, writes are normal". That heuristic is wrong: Murmur marks
// setChannelState idempotent too, which is reasonable — applying the same
// state twice has the same effect. The server rejected it with the same
// MarshalException getVersion produced.
//
// The rule is simply: the mode must match what the SLICE declares, and
// nothing about read-versus-write predicts it. Check each operation.
//
// This is also the first call that needs icesecretWRITE rather than
// icesecretread. Both are usually the same value, but a server that sets
// them differently will fail here while succeeding everywhere above.
bool SetChannel(SOCKET sock, int32_t requestId, const std::string& secret,
                const std::string& serverName, const std::string& serverCategory,
                const IceChannel& ch)
{
    std::vector<uint8_t> params;
    PutChannel(params, ch);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "setChannelState",
                kModeIdempotent, secret, params, payload, status)) return false;
    return status == 0;
}

// Server::addChannel(string name, int parent) → int (new channel's id).
// Server::removeChannel(int channelid) → void.
//
// Both checked against the current published MumbleServer.ice (and every
// legacy Murmur.ice mirror back to 1.2.0 — the signature and mode have not
// changed): NEITHER is declared `idempotent`, unlike get/setChannelState.
// So both use kModeNormal. That is the opposite of getChannelState/
// setChannelState, which is exactly the kind of assumption that bit this
// project twice already (getVersion and setChannelState are both
// idempotent despite one being a read and one a write) — so treat
// kModeNormal here as "read off the slice text", not "guessed from what
// the operation does", but ALSO treat it as unverified until a live log
// confirms it the way milestones 1-6 were confirmed. A wrong mode fails
// loudly (MarshalException, decoded and logged by Invoke) rather than
// silently, so the first real call will say clearly if this is wrong.
bool AddChannel(SOCKET sock, int32_t requestId, const std::string& secret,
                 const std::string& serverName, const std::string& serverCategory,
                 const std::string& name, int32_t parentId, int32_t& outChannelId)
{
    outChannelId = -1;

    std::vector<uint8_t> params;
    PutString(params, name);
    PutInt32(params, parentId);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "addChannel",
                kModeNormal, secret, params, payload, status)) return false;
    if (status != 0) return false;

    Reader r{ payload.data(), payload.data() + payload.size() };
    outChannelId = r.i32();
    return r.ok;
}

bool RemoveChannel(SOCKET sock, int32_t requestId, const std::string& secret,
                    const std::string& serverName, const std::string& serverCategory,
                    int32_t channelId)
{
    std::vector<uint8_t> params;
    PutInt32(params, channelId);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "removeChannel",
                kModeNormal, secret, params, payload, status)) return false;
    return status == 0;   // void reply — nothing to decode past the status
}

// Server::getUsers() -> UserMap (dictionary<int, User>). IS `idempotent`
// in the slice (checked directly against mumble-voip/mumble master's
// MumbleServer.ice — the primary source, not a legacy mirror), unlike
// addChannel/removeChannel above.
//
// Only one bit out of this is actually used — which channel each user is
// currently in — but a dictionary's wire encoding has no per-entry length
// prefix: correctly reaching entry N+1 requires having read every field of
// entry N's User struct, in its exact declared order, even the fields
// nothing else in this file needed before (hence Reader::i64()/f32()
// above — User::version2 is a `long`, User::udpPing/tcpPing are `float`).
//
// Field order, straight off the slice:
//   int session; int userid; bool mute; bool deaf; bool suppress;
//   bool prioritySpeaker; bool selfMute; bool selfDeaf; bool recording;
//   int channel; string name; int onlinesecs; int bytespersec;
//   int version; long version2; string release; string os;
//   string osversion; string identity; string context; string comment;
//   NetAddress address (= sequence<byte>); bool tcponly; int idlesecs;
//   float udpPing; float tcpPing;
// This is read-only decode-and-discard for every field but `channel` — none
// of it is ever written back, so (unlike IceChannel/GetChannel) there's no
// struct to keep in sync, just the right number of bytes to consume.
static bool GetOccupiedChannelIds(SOCKET sock, int32_t requestId, const std::string& secret,
                                   const std::string& serverName, const std::string& serverCategory,
                                   std::vector<int32_t>& outChannelIds)
{
    outChannelIds.clear();

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "getUsers",
                kModeIdempotent, secret, /*params=*/{}, payload, status)) return false;
    if (status != 0) return false;

    Reader r{ payload.data(), payload.data() + payload.size() };
    const size_t count = r.size();
    for (size_t i = 0; i < count && r.ok; ++i) {
        r.i32();                  // dictionary key (session — duplicated below)
        r.i32();                  // User.session
        r.i32();                  // userid
        r.byte();                 // mute
        r.byte();                 // deaf
        r.byte();                 // suppress
        r.byte();                 // prioritySpeaker
        r.byte();                 // selfMute
        r.byte();                 // selfDeaf
        r.byte();                 // recording
        const int32_t channel = r.i32();
        r.str();                  // name
        r.i32();                  // onlinesecs
        r.i32();                  // bytespersec
        r.i32();                  // version
        r.i64();                  // version2
        r.str();                  // release
        r.str();                  // os
        r.str();                  // osversion
        r.str();                  // identity
        r.str();                  // context
        r.str();                  // comment
        const size_t addrLen = r.size();   // NetAddress = sequence<byte>
        for (size_t b = 0; b < addrLen && r.ok; ++b) r.byte();
        r.byte();                 // tcponly
        r.i32();                  // idlesecs
        r.f32();                  // udpPing
        r.f32();                  // tcpPing

        if (r.ok) outChannelIds.push_back(channel);
    }
    return r.ok;
}

// Server::getChannels() -> ChannelMap (dictionary<int, Channel>). IS
// `idempotent` in the slice (checked against the primary source, same as
// getUsers). Same dictionary-decode shape as GetOccupiedChannelIds above,
// but each entry is a full Channel — reuses IceChannel and GetChannel's
// already-verified field order (id, name, parent, links, description,
// temporary, position) rather than re-deriving it. NOT YET live-verified —
// same caveat as the other newly added Ice calls.
static bool GetChannels(SOCKET sock, int32_t requestId, const std::string& secret,
                         const std::string& serverName, const std::string& serverCategory,
                         std::vector<IceChannel>& outChannels)
{
    outChannels.clear();

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "getChannels",
                kModeIdempotent, secret, /*params=*/{}, payload, status)) return false;
    if (status != 0) return false;

    Reader r{ payload.data(), payload.data() + payload.size() };
    const size_t count = r.size();
    for (size_t i = 0; i < count && r.ok; ++i) {
        r.i32(); // dictionary key (channel id — duplicated in the struct's own id field below)

        IceChannel ch;
        ch.id          = r.i32();
        ch.name        = r.str();
        ch.parent      = r.i32();
        ch.linkCount   = r.size();
        ch.links.clear();
        for (size_t l = 0; l < ch.linkCount && r.ok; ++l) ch.links.push_back(r.i32());
        ch.description = r.str();
        ch.temporary   = (r.byte() != 0);
        ch.position    = r.i32();

        if (r.ok) outChannels.push_back(std::move(ch));
    }
    return r.ok;
}



// ACL — one entry of Server::ACLList (getACL/setACL). Field order per
// MumbleServer.ice, checked against the primary source (mumble-voip/mumble
// master): applyHere, applySubs,
// inherited, userid, group, allow, deny.
struct IceAcl {
    bool        applyHere = true;
    bool        applySubs = true;
    bool        inherited = false;   // server-computed; round-tripped, not written meaningfully
    int32_t     userid    = -1;      // -1 when using `group` instead of a specific registered user
    std::string group;
    int32_t     allow     = 0;       // Permission bitmask
    int32_t     deny      = 0;       // Permission bitmask
};

// Group — one entry of Server::GroupList. Field order per MumbleServer.ice:
// name, inherited, inherit, inheritable, add, remove, members. `members`
// is server-computed effective membership — round-tripped on setACL like
// `inherited` is, same leniency this project's description round-trip
// already relies on (Mumble ignores read-only fields on write rather than
// rejecting the call).
struct IceGroup {
    std::string           name;
    bool                   inherited   = false;
    bool                   inherit     = true;
    bool                   inheritable = true;
    std::vector<int32_t>   add;
    std::vector<int32_t>   remove;
    std::vector<int32_t>   members;
};

// Server::getACL(channelid) -> out ACLList acls, out GroupList groups, out
// bool inherit. IS `idempotent` (checked against the primary source, same
// as getUsers/getChannels). NOT YET live-verified — same caveat as
// the other newly added Ice calls; the nested-sequence decode here is the
// biggest single piece of new decode logic added so far, so treat a
// mismatch here as the most likely place for a struct-order mistake to
// hide if something goes wrong on first live test.
static bool GetACL(SOCKET sock, int32_t requestId, const std::string& secret,
                    const std::string& serverName, const std::string& serverCategory,
                    int32_t channelId, std::vector<IceAcl>& outAcls,
                    std::vector<IceGroup>& outGroups, bool& outInherit)
{
    outAcls.clear();
    outGroups.clear();
    outInherit = true;

    std::vector<uint8_t> params;
    PutInt32(params, channelId);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, requestId, serverName, serverCategory, "getACL",
                kModeIdempotent, secret, params, payload, status)) return false;
    if (status != 0) return false;

    Reader r{ payload.data(), payload.data() + payload.size() };

    const size_t aclCount = r.size();
    for (size_t i = 0; i < aclCount && r.ok; ++i) {
        IceAcl a;
        a.applyHere = (r.byte() != 0);
        a.applySubs = (r.byte() != 0);
        a.inherited = (r.byte() != 0);
        a.userid    = r.i32();
        a.group     = r.str();
        a.allow     = r.i32();
        a.deny      = r.i32();
        if (r.ok) outAcls.push_back(std::move(a));
    }

    const size_t groupCount = r.size();
    for (size_t i = 0; i < groupCount && r.ok; ++i) {
        IceGroup g;
        g.name        = r.str();
        g.inherited   = (r.byte() != 0);
        g.inherit     = (r.byte() != 0);
        g.inheritable = (r.byte() != 0);
        const size_t addCount = r.size();
        for (size_t j = 0; j < addCount && r.ok; ++j) g.add.push_back(r.i32());
        const size_t removeCount = r.size();
        for (size_t j = 0; j < removeCount && r.ok; ++j) g.remove.push_back(r.i32());
        const size_t memberCount = r.size();
        for (size_t j = 0; j < memberCount && r.ok; ++j) g.members.push_back(r.i32());
        if (r.ok) outGroups.push_back(std::move(g));
    }

    outInherit = (r.byte() != 0);
    return r.ok;
}

// Server::setACL(channelid, acls, groups, inherit) -> void. IS idempotent
// — live-confirmed via a real MarshalException after this was
// shipped as Normal (see the fix note at the Invoke() call below). This
// project's own "every set/add/remove call is Normal" pattern
// (addChannel/removeChannel/setChannelState) does NOT hold universally —
// don't extend it to any future new Ice call without checking that one
// specifically too.
static bool SetACL(SOCKET sock, int32_t requestId, const std::string& secret,
                    const std::string& serverName, const std::string& serverCategory,
                    int32_t channelId, const std::vector<IceAcl>& acls,
                    const std::vector<IceGroup>& groups, bool inherit)
{
    std::vector<uint8_t> params;
    PutInt32(params, channelId);

    PutSize(params, acls.size());
    for (const auto& a : acls) {
        params.push_back(a.applyHere ? 1 : 0);
        params.push_back(a.applySubs ? 1 : 0);
        params.push_back(a.inherited ? 1 : 0);
        PutInt32(params, a.userid);
        PutString(params, a.group);
        PutInt32(params, a.allow);
        PutInt32(params, a.deny);
    }

    PutSize(params, groups.size());
    for (const auto& g : groups) {
        PutString(params, g.name);
        params.push_back(g.inherited ? 1 : 0);
        params.push_back(g.inherit ? 1 : 0);
        params.push_back(g.inheritable ? 1 : 0);
        PutSize(params, g.add.size());
        for (int32_t v : g.add) PutInt32(params, v);
        PutSize(params, g.remove.size());
        for (int32_t v : g.remove) PutInt32(params, v);
        PutSize(params, g.members.size());
        for (int32_t v : g.members) PutInt32(params, v);
    }

    params.push_back(inherit ? 1 : 0);

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    // Live-confirmed via a real MarshalException:
    // "expected = ::Ice::Idempotent received = ::Ice::Normal". setACL is
    // idempotent, contrary to this project's addChannel/removeChannel/
    // setChannelState pattern (all genuinely Normal) — the "every setter
    // is Normal" assumption doesn't hold universally across the slice.
    // Corrected from the server's own error, not re-derived by guessing.
    if (!Invoke(sock, requestId, serverName, serverCategory, "setACL",
                kModeIdempotent, secret, params, payload, status)) return false;
    return status == 0;
}



// Meta::getVersion — the cheapest operation that actually RETURNS data.
//
// Chosen for milestone 3 over anything more useful because its reply is
// three int32s and a string: enough to prove encapsulation and string
// decoding, with nothing that needs proxy or struct handling. It also
// answers a question that matters for the next step — Mumble 1.5+ renamed
// the slice from Murmur to MumbleServer, so the version decides which
// identity and interface names the real calls must use.
void SendGetVersion(SOCKET sock, const std::string& secret)
{
    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    // getVersion is `idempotent` in Murmur's slice — see kModeIdempotent.
    if (!Invoke(sock, 2, "Meta", "", "getVersion", kModeIdempotent, secret, {}, payload, status)) return;

    if (status != 0) {
        // Invoke() has already logged the server's own description.
        //
        // Status 5 on a real operation while ice_ping succeeded is the
        // expected shape of an Ice SECRET problem: ice_ping is answered by
        // the Ice runtime itself and never reaches Murmur's servant, so it
        // does not exercise the context at all. getVersion does. If the
        // description above mentions the secret, compare config.ini's
        // ice_secret against mumble-server.ini's icesecretread.
        return;
    }

    Reader r{ payload.data(), payload.data() + payload.size() };
    const int32_t major = r.i32();
    const int32_t minor = r.i32();
    const int32_t patch = r.i32();
    const std::string text = r.str();

    if (!r.ok) {
        LOG_WARN("[IceClient] getVersion reply did not decode — %zu payload bytes. The out-param "
            "order assumed here is (int major, int minor, int patch, string text).",
            payload.size());
        return;
    }

    LOG_DIAG("[IceClient] Mumble server version %d.%d.%d ('%hs') — REPLY DECODING CONFIRMED. "
        "Slice naming for the next step: %hs.",
        major, minor, patch, text.c_str(),
        (major > 1 || (major == 1 && minor >= 5))
            ? "MumbleServer (1.5+)" : "Murmur (pre-1.5)");
}


SOCKET ConnectWithTimeout(const std::string& host, int port, int timeoutMs, int& outErr)
{
    outErr = 0;
    addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char portStr[16] = {};
    _snprintf_s(portStr, sizeof(portStr), _TRUNCATE, "%d", port);

    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) {
        outErr = WSAGetLastError();
        return INVALID_SOCKET;
    }

    SOCKET sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock == INVALID_SOCKET) { freeaddrinfo(res); return INVALID_SOCKET; }

    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    connect(sock, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);

    fd_set wr; FD_ZERO(&wr); FD_SET(sock, &wr);
    timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;

    const int sel = select(0, nullptr, &wr, nullptr, &tv);
    if (sel <= 0) {
        // sel == 0 is the timeout case; SO_ERROR is not meaningful then.
        outErr = (sel == 0) ? 0 : WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    // SO_ERROR, not WSAGetLastError: on a non-blocking connect the real
    // result lives on the socket, and WSAGetLastError() would still be
    // WSAEWOULDBLOCK from the connect() call above.
    int err = 0; int len = sizeof(err);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0 || err != 0) {
        outErr = err ? err : WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    nb = 0;
    ioctlsocket(sock, FIONBIO, &nb);   // back to blocking for the read below
    return sock;
}

// Reads the ValidateConnection message an Ice server sends unprompted on
// connect. Verified against a live Mumble 1.5.857:
//   49 63 65 50 | proto 1.0 | enc 1.0 | type 3 | comp 0 | size 14
//
// Kept as a real check rather than a skipped read: if the far end is not
// Ice (a wrong port, or something else listening), this is where that is
// caught, before any request is sent into it.
bool ReadValidateConnection(SOCKET sock, const std::string& host)
{
    uint8_t hdr[kIceHeaderSize] = {};
    if (!RecvExact(sock, hdr, kIceHeaderSize)) {
        LOG_WARN("[IceClient] %s:%d accepted the connection but sent no Ice handshake — "
            "that port is probably not an Ice endpoint.", host.c_str(), g_cfg.icePort);
        return false;
    }

    const bool magicOk = (hdr[0] == 'I' && hdr[1] == 'c' && hdr[2] == 'e' && hdr[3] == 'P');
    const uint32_t msgSize = (uint32_t)ReadInt32(hdr + 10);

    if (!magicOk || hdr[8] != kMsgValidateConnection || msgSize != kIceHeaderSize) {
        LOG_WARN("[IceClient] Unexpected handshake from %s:%d — %02X %02X %02X %02X "
            "type %u size %u (expected 'IceP' type %u size %zu).",
            host.c_str(), g_cfg.icePort, hdr[0], hdr[1], hdr[2], hdr[3],
            hdr[8], msgSize, kMsgValidateConnection, kIceHeaderSize);
        return false;
    }
    return true;
}

} // anonymous namespace

// Genuinely needs to live OUT here, at real ETUM::ice
// scope, not inside the anonymous namespace above (every other Invoke-style
// helper in this file correctly stays internal-linkage there, but this one
// is declared public in mod_ice_client.h — mod_ice_channel_bootstrap.cpp
// calls it directly). Leaving the definition inside the anonymous
// namespace while only dropping `static` from it didn't actually change
// its linkage (anonymous-namespace membership does that regardless of the
// `static` keyword), so the header declaration and this definition ended
// up as two distinct, ambiguous overloads in the same translation unit —
// caught by the compiler, not silently wrong, but real functions can't be
// split from the header they're declared in.
//
// Not cryptographic — this only needs to be unguessable by a player, not
// resistant to a determined attacker with wire access (same security bar
// as the existing static group_channel_password already deployed).
std::string GenerateRandomPassword()
{
    static const char kAlphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(0, (int)sizeof(kAlphabet) - 2);
    std::string out;
    out.reserve(20);
    for (int i = 0; i < 20; ++i) out += kAlphabet[dist(gen)];
    return out;
}


void IceClient::threadFunc()
{
    LOG_DIAG("[IceClient] Background thread started.");

    while (m_running.load(std::memory_order_relaxed))
    {
        const std::string host = resolveIceHost();

        if (host.empty()) {
            LOG_DIAG("[IceClient] No Ice host resolved yet — nothing to connect to.");
        } else {
            m_state.store(IceConnState::Connecting, std::memory_order_relaxed);

            int connErr = 0;
            SOCKET sock = ConnectWithTimeout(host, g_cfg.icePort, 3000, connErr);
            if (sock == INVALID_SOCKET) {
                LOG_WARN("[IceClient] Connect to %s:%d failed (WSA %d): %hs",
                    host.c_str(), g_cfg.icePort, connErr, ConnectErrorMeaning(connErr));
            } else {
                DWORD rcvTimeout = 5000;
                setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout, sizeof(rcvTimeout));

                if (!ReadValidateConnection(sock, host)) {
                    closesocket(sock);
                } else if (!ResolveServerIdentity((uintptr_t)sock)) {
                    // Without the virtual server's identity nothing else can
                    // be invoked, so this is a failed connection rather than
                    // a degraded one.
                    closesocket(sock);
                } else {
                    {
                        std::lock_guard<std::mutex> lk(m_ioMtx);
                        m_sock = (uintptr_t)sock;
                    }
                    m_state.store(IceConnState::Connected, std::memory_order_relaxed);
                    LOG_BASIC("[IceClient] Connected to %s:%d — virtual server identity "
                        "'%hs'/'%hs'. Channel operations are available.",
                        host.c_str(), g_cfg.icePort,
                        m_serverName.c_str(), m_serverCategory.c_str());

                    // One-shot verification. See m_probesRun — re-running the
                    // write self-test on every reconnect would touch a live
                    // server's root channel every 30 seconds.
                    if (!m_probesRun) {
                        m_probesRun = true;
                        std::lock_guard<std::mutex> lk(m_ioMtx);
                        SendGetVersion(sock, g_cfg.iceSecret);
                    }

                    // Subscribers can now actually invoke operations, which
                    // is why the callbacks fire HERE and not at milestone 1.
                    std::vector<OnConnectedCallback> cbs;
                    {
                        std::lock_guard<std::mutex> lk(m_callbackMtx);
                        cbs = m_onConnectedCallbacks;
                    }
                    for (auto& cb : cbs) {
                        if (cb) cb();
                    }

                    // Hold the connection. Ice has no heartbeat of its own
                    // here, so an ice_ping doubles as a liveness check: if it
                    // fails, the link is gone and the outer loop reconnects.
                    while (m_running.load(std::memory_order_relaxed)) {
                        for (int i = 0; i < 30 && m_running.load(std::memory_order_relaxed); ++i)
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                        if (!m_running.load(std::memory_order_relaxed)) break;

                        std::lock_guard<std::mutex> lk(m_ioMtx);
                        std::vector<uint8_t> payload;
                        uint8_t status = 0xFF;
                        if (!Invoke(sock, m_nextRequestId++, "Meta", "", "ice_ping",
                                    kModeNormal, g_cfg.iceSecret, {}, payload, status)) {
                            LOG_WARN("[IceClient] Keep-alive ping failed — reconnecting.");
                            break;
                        }
                    }

                    {
                        std::lock_guard<std::mutex> lk(m_ioMtx);
                        m_sock = 0;
                    }
                    closesocket(sock);
                }
            }
            m_state.store(IceConnState::Disconnected, std::memory_order_relaxed);
        }

        if (!m_running.load(std::memory_order_relaxed)) break;
        for (int i = 0; i < 30 && m_running.load(std::memory_order_relaxed); ++i)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    LOG_DIAG("[IceClient] Background thread exited");
}

bool IceClient::ResolveServerIdentity(uintptr_t sockRaw)
{
    const SOCKET sock = (SOCKET)sockRaw;

    std::vector<uint8_t> payload;
    uint8_t status = 0xFF;
    if (!Invoke(sock, m_nextRequestId++, "Meta", "", "getBootedServers",
                kModeIdempotent, g_cfg.iceSecret, {}, payload, status)) return false;
    if (status != 0) return false;   // Invoke logged the server's own reason

    Reader r{ payload.data(), payload.data() + payload.size() };
    const size_t count = r.size();
    if (!r.ok) return false;

    if (count == 0) {
        LOG_WARN("[IceClient] Mumble reports no running virtual servers — nothing to "
            "publish to. Is the virtual server started?");
        return false;
    }

    // The first booted server. A Mumble host running several virtual
    // servers would need one chosen deliberately; that is a config question
    // rather than a protocol one, and there is exactly one here.
    const IceProxy px = ReadProxy(r);
    if (!r.ok || px.isNull) {
        LOG_WARN("[IceClient] Could not decode the virtual server proxy.");
        return false;
    }

    m_serverName     = px.name;
    m_serverCategory = px.category;

    if (count > 1) {
        LOG_DIAG("[IceClient] %zu virtual servers running — using the first ('%hs'/'%hs'). "
            "Selecting a specific one would need a config key.",
            count, m_serverName.c_str(), m_serverCategory.c_str());
    }
    return true;
}

// ── Public API ────────────────────────────────────────────────────────────
//
// Both are called from OTHER threads than the one that owns the socket, so
// both take m_ioMtx for the whole request/reply exchange. Ice cannot
// interleave two exchanges on one connection — without this lock, two
// callers would read each other's replies.

bool IceClient::getRootChannelDescription(std::string& outDescription)
{
    outDescription.clear();
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    IceChannel ch;
    size_t leftover = 0;
    if (!GetChannel((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                    m_serverName, m_serverCategory, 0, ch, leftover)) return false;

    outDescription = ch.description;
    return true;
}

bool IceClient::setRootChannelDescription(const std::string& newDescription)
{
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    // Read-modify-write, never construct a Channel from scratch: the struct
    // carries name, parent, links, temporary and position as well, and
    // writing back defaults for those would rename the root channel and
    // unlink every channel on the server.
    IceChannel ch;
    size_t leftover = 0;
    if (!GetChannel((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                    m_serverName, m_serverCategory, 0, ch, leftover)) return false;

    if (leftover != 0) {
        LOG_WARN("[IceClient] Refusing to write the root channel: it decoded with %zu "
            "trailing byte(s) this build does not understand, and writing would discard "
            "them.", leftover);
        return false;
    }

    ch.description = newDescription;
    return SetChannel((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                      m_serverName, m_serverCategory, ch);
}

bool IceClient::addChannel(const std::string& name, int32_t parentId, int32_t& outChannelId)
{
    outChannelId = -1;
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    return AddChannel((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                       m_serverName, m_serverCategory, name, parentId, outChannelId);
}

bool IceClient::removeChannel(int32_t channelId)
{
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    return RemoveChannel((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                          m_serverName, m_serverCategory, channelId);
}

bool IceClient::isChannelEmpty(int32_t channelId, bool& outEmpty)
{
    outEmpty = true;
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    std::vector<int32_t> occupied;
    if (!GetOccupiedChannelIds((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                                m_serverName, m_serverCategory, occupied)) return false;

    outEmpty = std::find(occupied.begin(), occupied.end(), channelId) == occupied.end();
    return true;
}

bool IceClient::getChannels(std::vector<ChannelInfo>& outChannels)
{
    outChannels.clear();
    std::lock_guard<std::mutex> lk(m_ioMtx);
    if (!m_sock) return false;

    std::vector<IceChannel> full;
    if (!GetChannels((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                      m_serverName, m_serverCategory, full)) return false;

    outChannels.reserve(full.size());
    for (const auto& ch : full)
        outChannels.push_back(ChannelInfo{ ch.id, ch.name, ch.parent });
    return true;
}

bool IceClient::findChannelByName(const std::string& name, int32_t& outChannelId)
{
    std::vector<ChannelInfo> all;
    if (!getChannels(all)) return false;

    for (const auto& ch : all) {
        if (ch.name == name) {
            outChannelId = ch.id;
            return true;
        }
    }
    return false;
}

bool IceClient::applyTemplateACL(int32_t channelId, int32_t templateChannelId,
    const std::string& templateCurrentPassword, const std::string& desiredPassword,
    std::string& outPassword)
{
    outPassword.clear();

    std::vector<IceAcl> acls;
    std::vector<IceGroup> groups;
    bool inherit = false;
    {
        std::lock_guard<std::mutex> lk(m_ioMtx);
        if (!m_sock) return false;
        if (!GetACL((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                    m_serverName, m_serverCategory, templateChannelId, acls, groups, inherit)) {
            LOG_WARN("[IceClient] applyTemplateACL(channel=%d): getACL(template=%d) failed",
                channelId, templateChannelId);
            return false;
        }
    }

    // getACL(Alive)
    // returns entries for Mumble's built-in "all"/"auth"/"admin" groups
    // too, and entries INHERITED from a parent Alive doesn't own — sending
    // ALL of that straight back via setACL on a sibling channel was wrong:
    // it tried to stamp Alive's own local all/auth/admin overrides onto
    // the new channel instead of letting it use its own natural defaults,
    // and it re-declared parent-inherited entries as if they were local
    // (redundant at best on a channel that shares the same parent as
    // Alive and so already inherits the same things naturally).
    //
    // Kept: ACL entries that are genuinely LOCAL to Alive (inherited ==
    // false) — this is the actual substance of Alive's restriction (e.g.
    // deny Enter to "all", allow Enter to the password group) and DOES
    // need to carry over; an ACL entry referencing the built-in group
    // name "all" by string is fine and necessary here, it's only a Group
    // STRUCT override for "all" itself that gets dropped below.
    // Kept: Group entries that are local (inherited == false) AND not one
    // of Mumble's built-in names.
    static const char* const kBuiltinGroupNames[] = { "all", "auth", "admin" };
    auto isBuiltinGroupName = [](const std::string& name) {
        for (const char* b : kBuiltinGroupNames)
            if (_stricmp(name.c_str(), b) == 0) return true;
        return false;
    };

    std::vector<IceAcl> localAcls;
    for (auto& a : acls) if (!a.inherited) localAcls.push_back(std::move(a));

    std::vector<IceGroup> localGroups;
    for (auto& g : groups)
        if (!g.inherited && !isBuiltinGroupName(g.name)) localGroups.push_back(std::move(g));

    // The
    // previous version of this function looked for the password group only
    // in `localGroups` — wrong assumption: a Mumble password/token group
    // (internally named "#<password>", confirmed against the project's own
    // ACL screenshots — displayed as "@#<password>", where "@" is just how
    // the client marks ANY group and "#" is genuinely part of the stored
    // name) apparently does NOT always show up as its own Group entry in
    // getACL's reply — it can exist ONLY as the `group` string on the ACL
    // rule that grants it Enter. Searching `localGroups` alone came back
    // empty in that case, so nothing ever got renamed — silent, no
    // warning, exactly what was reported (screenshots showed the clone
    // still carrying Alive's own "<alive channel password>" verbatim).
    //
    // Fixed as suggested: search by the actual KNOWN
    // value instead of trying to infer which entry is "the" password
    // group. templateCurrentPassword is the template channel's own
    // configured password (e.g. g_cfg.aliveChannelPassword) — passed in by
    // the caller, which already has it. Tries both the bare password and
    // the "#"-prefixed stored form, checking ACL entries FIRST (that's
    // where it's reliably present) and falling back to the old
    // exactly-one-candidate heuristic only if templateCurrentPassword is
    // blank or doesn't match anything (e.g. an admin who set a real Mumble
    // password but never filled in the companion.ini field for it).
    std::string oldGroupName;
    if (!templateCurrentPassword.empty()) {
        const std::string hashForm = "#" + templateCurrentPassword;
        for (const auto& a : localAcls) {
            if (a.group == templateCurrentPassword || a.group == hashForm) {
                oldGroupName = a.group;
                break;
            }
        }
        if (oldGroupName.empty()) {
            for (const auto& g : localGroups) {
                if (g.name == templateCurrentPassword || g.name == hashForm) {
                    oldGroupName = g.name;
                    break;
                }
            }
        }
    }
    if (oldGroupName.empty()) {
        if (localGroups.size() == 1) {
            oldGroupName = localGroups.front().name;
            LOG_DIAG("[IceClient] applyTemplateACL(channel=%d): templateCurrentPassword "
                "didn't match anything — falling back to the single remaining custom group "
                "('%s').", channelId, oldGroupName.c_str());
        } else if (localGroups.size() > 1) {
            LOG_DIAG("[IceClient] applyTemplateACL(channel=%d): template has %zu custom groups "
                "besides all/auth/admin and none matched templateCurrentPassword — ambiguous "
                "which is the password/token group, so none will be renamed; cloning them "
                "as-is.", channelId, localGroups.size());
        }
    }

    std::string newPassword;
    if (!oldGroupName.empty()) {
        // desiredPassword lets the caller pin a specific password
        // (dead_channel_password/global_channel_password/
        // group_channel_password/channel_password precedence — see
        // mod_ice_channel_bootstrap.cpp) instead of always rolling a
        // fresh random one.
        newPassword = !desiredPassword.empty() ? desiredPassword : GenerateRandomPassword();
        // "#" prefix is genuinely part of the stored name (see the fix
        // note above) — dropping it (as the previous version did) would
        // produce a group name Mumble likely doesn't recognize as a
        // password/token group at all.
        const std::string newGroupName = "#" + newPassword;
        for (auto& g : localGroups) if (g.name == oldGroupName) g.name = newGroupName;
        for (auto& a : localAcls)   if (a.group == oldGroupName) a.group = newGroupName;
    }

    bool aclOk = false;
    {
        std::lock_guard<std::mutex> lk(m_ioMtx);
        if (!m_sock) return false;
        aclOk = SetACL((SOCKET)m_sock, m_nextRequestId++, g_cfg.iceSecret,
                        m_serverName, m_serverCategory, channelId, localAcls, localGroups, inherit);
    }
    if (!aclOk) {
        LOG_WARN("[IceClient] applyTemplateACL(channel=%d): setACL failed — channel is left "
            "with whatever permissions it already had (default-open if just created), NOT the "
            "template's restricted ones.", channelId);
        return false;
    }

    outPassword = newPassword; // empty if the template had no password group — not an error
    return true;
}

bool IceClient::createChannelFromTemplate(const std::string& name, int32_t parentId,
    int32_t templateChannelId, const std::string& templateCurrentPassword,
    const std::string& desiredPassword, int32_t& outChannelId, std::string& outPassword)
{
    outChannelId = -1;
    outPassword.clear();

    // A channel by this name may already exist from a
    // PRIOR call whose setACL step failed (e.g. the mode-bug this session
    // hit) — that earlier attempt already created it, just left it
    // unprotected. Reuse it and retry the ACL rather than calling
    // addChannel again, or a failing setACL means a new duplicate channel
    // every single retry (exactly what happened before this fix — see
    // mod_ice_group_channels.cpp's reconcile cycle, which calls this
    // again every 15s until it succeeds).
    int32_t existingId = -1;
    if (findChannelByName(name, existingId)) {
        LOG_DIAG("[IceClient] createChannelFromTemplate('%s'): channel already exists "
            "(id=%d) — reusing it instead of creating a duplicate; retrying ACL apply.",
            name.c_str(), existingId);
        outChannelId = existingId;
        if (!applyTemplateACL(existingId, templateChannelId, templateCurrentPassword,
                desiredPassword, outPassword)) return false;
        return true;
    }

    int32_t newChannelId = -1;
    if (!addChannel(name, parentId, newChannelId)) {
        LOG_WARN("[IceClient] createChannelFromTemplate('%s'): addChannel failed", name.c_str());
        return false;
    }

    outChannelId = newChannelId; // report it even if the ACL step below fails — see applyTemplateACL
    if (!applyTemplateACL(newChannelId, templateChannelId, templateCurrentPassword,
            desiredPassword, outPassword)) {
        LOG_WARN("[IceClient] createChannelFromTemplate('%s'): channel (id=%d) was created but "
            "ACL apply failed — see applyTemplateACL's own log line. Left in whatever state "
            "that call left it in rather than assumed protected.", name.c_str(), newChannelId);
        return false;
    }

    return true;
}

} // namespace ETUM::ice
