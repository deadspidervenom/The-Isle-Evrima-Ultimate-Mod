// ============================================================
// PURPOSE: LogRelayTailer implementation — see mod_log_relay.h for the
//          full design rationale (why this is separate from LogWatcher).
// ============================================================
#include "mod_log_relay.h"

#include <vector>
#include <chrono>

#include "mod_companion_server.h"  // g_companionServer.PushToAllAdmins
#include "mod_companion_json.h"    // json::JsonEscape
#include "mod_logger.h"

namespace ETUM::companion {

void LogRelayTailer::start(const std::wstring& filePath, std::string source, int pollIntervalMs)
{
    if (m_running.load()) return; // already running — mirrors LogWatcher::start's own guard

    m_filePath        = filePath;
    m_source           = std::move(source);
    m_pollIntervalMs   = pollIntervalMs;
    m_lastReadPosition = 0;

    m_running.store(true);
    m_thread = std::thread(&LogRelayTailer::threadFunc, this);
}

void LogRelayTailer::stop()
{
    if (!m_running.load()) return;
    m_running.store(false);
    if (m_thread.joinable())
        m_thread.join();
}

void LogRelayTailer::threadFunc()
{
    // Pre-build the JSON prefix/suffix once — only the line content itself
    // (which needs escaping) changes per push. Matches the
    // BuildPointsUpdatePush / BuildPlaytimeUpdatePush envelope convention
    // in mod_companion_points.cpp: {"push":"TYPE", ...fields}.
    const std::string sourceEscaped = json::JsonEscape(m_source);

    while (m_running.load())
    {
        // Same sharing-flag reasoning as the client-side tail
        // (PluginLogStreamViewModel.TailLoopAsync): FILE_SHARE_READ |
        // FILE_SHARE_WRITE | FILE_SHARE_DELETE lets us read alongside
        // whatever process is actively appending to (or rotating) this
        // file without blocking it or being blocked by it.
        HANDLE hFile = ::CreateFileW(
            m_filePath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);

        if (hFile == INVALID_HANDLE_VALUE)
        {
            // File doesn't exist yet (or is momentarily locked during
            // rotation) — same "retry, don't error out" posture as
            // LogWatcher's own Phase 1 wait-for-file loop.
            for (int waited = 0; waited < m_pollIntervalMs && m_running.load(); waited += 50)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        LARGE_INTEGER size{};
        if (::GetFileSizeEx(hFile, &size))
        {
            const int64_t currentSize = size.QuadPart;

            // Shrunk = rotated — start over from 0 rather than seeking
            // past EOF or missing the post-rotation content (identical
            // rotation-detection logic to the client-side tail).
            if (currentSize < m_lastReadPosition)
                m_lastReadPosition = 0;

            int64_t toRead = currentSize - m_lastReadPosition;
            if (toRead > 0)
            {
                LARGE_INTEGER seekPos{};
                seekPos.QuadPart = m_lastReadPosition;
                ::SetFilePointerEx(hFile, seekPos, nullptr, FILE_BEGIN);

                std::vector<char> buffer(static_cast<size_t>(toRead));
                DWORD totalRead = 0;
                while (static_cast<int64_t>(totalRead) < toRead)
                {
                    DWORD n = 0;
                    BOOL ok = ::ReadFile(hFile, buffer.data() + totalRead,
                        static_cast<DWORD>(toRead) - totalRead, &n, nullptr);
                    if (!ok || n == 0) break; // shouldn't happen mid-file, but don't spin if it does
                    totalRead += n;
                }
                m_lastReadPosition += totalRead;

                // Split on '\n', trim trailing '\r' — same as the
                // client-side tail. Any trailing partial line (no '\n'
                // yet) is naturally left unconsumed since
                // m_lastReadPosition only advances by totalRead, and
                // we'll pick it up whole next tick once the '\n' lands.
                std::string text(buffer.data(), totalRead);
                size_t start = 0;
                while (start < text.size())
                {
                    size_t nl = text.find('\n', start);
                    if (nl == std::string::npos)
                    {
                        // No newline yet — rewind m_lastReadPosition to
                        // the start of this partial line so it's re-read
                        // (whole) once completed.
                        m_lastReadPosition -= static_cast<int64_t>(text.size() - start);
                        break;
                    }

                    std::string line = text.substr(start, nl - start);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();

                    if (!line.empty() && m_running.load())
                    {
                        std::string push = "{\"push\":\"LOG_LINE\",\"source\":\"" + sourceEscaped +
                            "\",\"line\":\"" + json::JsonEscape(line) + "\"}";
                        ETUM::companion::g_companionServer.PushToAllAdmins(push);
                    }

                    start = nl + 1;
                }
            }
        }

        ::CloseHandle(hFile);

        for (int waited = 0; waited < m_pollIntervalMs && m_running.load(); waited += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

} // namespace ETUM::companion
