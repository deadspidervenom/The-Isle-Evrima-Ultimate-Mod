#pragma once
// ============================================================
// PURPOSE: IOCP TCP server — accepts Mumble plugin connections, dispatches
//          USERPRESENT / USERLEFT / GETCONFIG / GETPOS / HEARTBEAT commands.
//
// Notes:
//   Server uses Windows IOCP (IO Completion Ports) for the accept/receive
//   side, handling up to 600 simultaneous Mumble client connections.
//   Each accepted client socket is put into a ClientSession struct tracked
//   in g_sessions (an unordered_map protected by a shared_mutex).
//
//   Per-client I/O model:
//   Accept side: IOCP with WSAAccept + CompletionKey = client socket handle.
//   Receive side: WSARecv posted per-client; completion drains into a
//   line accumulator and dispatches complete \n-terminated commands.
//   Send side: WSASend (blocking-style with retry) on a dedicated per-client
//   thread. This keeps the send path simple while the receive/accept side
//   stays async.
//
//   Commands are text lines (\n-delimited). Max line = 4096 bytes.
//   TCP persistence: connections live as long as Mumble is open.
//   Idle timeout: connection_timeout seconds (from config.ini, default 30 s).
//   HEARTBEAT resets the idle timer; Mumble plugin sends it every ~10 s.
//
//   TCP thread count:
//   1 IOCP worker thread (accept + receive completions)
//   N per-client send threads (one per active client — acceptable at 500 players)
//   1 timeout sweeper thread (checks idle sessions every 10 s)
//   Total overhead: ~1–502 threads. Well within Windows limits.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <Windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <atomic>
#include <queue>
#include <condition_variable>

namespace ETUM {

// ── Per-client session ────────────────────────────────────────────────────────
// One instance per accepted connection. NOT thread-safe internally; the caller
// must hold the g_sessionsMtx read-lock before accessing any field.
struct ClientSession {
    SOCKET   sock            = INVALID_SOCKET;
    uint64_t lastActivityMs  = 0;            // GetTickCount64() on last message
    std::string certHash;                    // set after USERPRESENT succeeds
    std::string mumbleUsername;              // NEW — from USERPRESENT, used for the no-IP
    std::string recvBuf;                     // partial-line accumulation buffer
    std::string peerIp;                      // dotted-decimal string (set on accept)
    bool     isLinked        = false;        // true once USERPRESENT returns LINKED

    // Output queue: commands push strings here; the send thread drains it.
    std::mutex              sendMtx;
    std::queue<std::string> sendQueue;
    std::condition_variable sendCv;
    std::thread             sendThread;
    std::atomic<bool>       sendRunning{false};

    // Non-copyable (unique_ptr'd)
    ClientSession()  = default;
    ~ClientSession() = default;
    ClientSession(const ClientSession&)            = delete;
    ClientSession& operator=(const ClientSession&) = delete;
};

// ── TCP Server ───────────────────────────────────────────────────────────────
class TcpServer {
public:
    TcpServer()  = default;
    ~TcpServer() { stop(); }

    TcpServer(const TcpServer&)            = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // Start listening. bindAddr e.g. "0.0.0.0", port e.g. 27020.
    // maxConns = max simultaneous clients (default 600).
    // timeoutSec = seconds of inactivity before client is dropped.
    // Returns false if bind or listen fails.
    bool start(const std::string& bindAddr, uint16_t port,
               int maxConns = 600, int timeoutSec = 30);

    // Signal all threads to stop and wait for them to exit.
    void stop();

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

    // Send a string to all currently connected clients (e.g. broadcast events).
    void broadcast(const std::string& msg);

private:
    // ── Accept / receive loop (IOCP worker) ───────────────────────────────────
    void acceptThread();
    void recvThread(std::shared_ptr<ClientSession> sess);

    // ── Per-client send thread ─────────────────────────────────────────────────
    void sendThreadFunc(std::shared_ptr<ClientSession> sess);

    // ── Timeout sweeper ───────────────────────────────────────────────────────
    void sweepThread();

    // ── Command dispatch ──────────────────────────────────────────────────────
    // Processes one complete \n-stripped command line. sess is the originating session.
    // Runs on the recvThread for that session.
    void dispatchCommand(std::shared_ptr<ClientSession> sess,
                         const std::string& line);

    // Command handlers (each builds a response string and calls sess->enqueue()):
    void handleUserPresent (std::shared_ptr<ClientSession>, const std::string& certHash);
    void handleUserLeft    (std::shared_ptr<ClientSession>, const std::string& certHash);
    void handleGetConfig   (std::shared_ptr<ClientSession>, const std::string& certHash);
    void handleGetPos      (std::shared_ptr<ClientSession>, const std::string& certHash);
    void handleHeartbeat   (std::shared_ptr<ClientSession>);

    // Enqueue a response string for async send.
    static void enqueueResponse(std::shared_ptr<ClientSession> sess, std::string msg);

    // Build the GETCONFIG JSON blob from current config + presence state.
    std::string buildConfigJson(bool isLinked,
                                const std::string& steamId64,
                                const std::string& certHash) const;

    // Close and remove a session from the map.
    void closeSession(const std::string& key, const char* reason);

    // ── State ─────────────────────────────────────────────────────────────────
    SOCKET            m_listenSock   = INVALID_SOCKET;
    int               m_maxConns     = 600;
    int               m_timeoutSec   = 30;
    std::atomic<bool> m_running{false};

    mutable std::shared_mutex m_sessionsMtx;
    // Key: "<ip>:<sock>" — a unique string per connection
    std::unordered_map<std::string, std::shared_ptr<ClientSession>> m_sessions;

    std::thread m_acceptThread;
    std::thread m_sweepThread;
};

// ── Global server instance ────────────────────────────────────────────────────
extern TcpServer g_tcpServer;

} // namespace ETUM
