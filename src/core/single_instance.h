#pragma once

#include "core/types.h"

#include <windows.h>
#include <cwctype>
#include <string_view>

namespace hs {

struct StartupArgs {
    bool start_minimized = false;
    bool updated_cleanup = false;
    bool force_rebuild   = false;
    bool open_analyzer   = false;
    bool relaunch        = false;
    u32  wait_pid        = 0;

    [[nodiscard]] constexpr bool is_relaunch() const noexcept {
        return relaunch || updated_cleanup || force_rebuild || wait_pid != 0;
    }
};

[[nodiscard]] inline StartupArgs parse_startup_args(const wchar_t* cmdline) noexcept {
    StartupArgs out{};
    if (!cmdline || *cmdline == L'\0') return out;

    auto next_token = [](const wchar_t*& p) -> std::wstring_view {
        while (*p && std::iswspace(*p)) ++p;
        if (!*p) return {};
        const wchar_t* start = p;
        if (*p == L'"') {
            ++start;
            ++p;
            while (*p && *p != L'"') ++p;
            const std::wstring_view tok(start, static_cast<size_t>(p - start));
            if (*p == L'"') ++p;
            return tok;
        }
        while (*p && !std::iswspace(*p)) ++p;
        return std::wstring_view(start, static_cast<size_t>(p - start));
    };

    const wchar_t* p = cmdline;
    for (;;) {
        const std::wstring_view tok = next_token(p);
        if (tok.empty()) break;

        if (tok == L"--startup") {
            out.start_minimized = true;
        } else if (tok == L"--updated-cleanup") {
            out.updated_cleanup = true;
        } else if (tok == L"--force-rebuild") {
            out.force_rebuild = true;
        } else if (tok == L"--open-analyzer") {
            out.open_analyzer = true;
        } else if (tok == L"--relaunch") {
            out.relaunch = true;
        } else if (tok == L"--wait-pid") {
            const std::wstring_view pid_tok = next_token(p);
            u64 val = 0;
            bool ok = !pid_tok.empty();
            for (wchar_t ch : pid_tok) {
                if (ch < L'0' || ch > L'9') { ok = false; break; }
                val = val * 10ULL + static_cast<u64>(ch - L'0');
                if (val > 0xFFFFFFFFULL) { ok = false; break; }
            }
            if (ok) out.wait_pid = static_cast<u32>(val);
        }
    }
    return out;
}

// Single-instance mutex guard with race-free relaunch handoff (e.g. UAC elevation or self-update).
class SingleInstanceGuard {
public:
    SingleInstanceGuard() = default;
    ~SingleInstanceGuard() { release(); }

    SingleInstanceGuard(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard& operator=(const SingleInstanceGuard&) = delete;

    // Returns true if this process now owns the single-instance lock (or lock cannot be created).
    // When wait_for_handoff is true (relaunch/elevation/update), waits up to timeout_ms for the
    // exiting previous instance to release the mutex instead of immediately bailing out.
    bool acquire(const wchar_t* mutex_name,
                 bool wait_for_handoff,
                 u32 wait_pid = 0,
                 DWORD timeout_ms = 15000) noexcept {
        release();
        if (!mutex_name || *mutex_name == L'\0') return true;

        handle_ = CreateMutexW(nullptr, TRUE, mutex_name);
        const DWORD err = GetLastError();

        if (!handle_) {
            // Different-user UAC elevation may receive ERROR_ACCESS_DENIED on the existing user's mutex.
            // Wait for the previous process PID to exit so the old instance finishes teardown, then retry.
            if (err == ERROR_ACCESS_DENIED && wait_for_handoff && wait_pid != 0) {
                HANDLE hOld = OpenProcess(SYNCHRONIZE, FALSE, wait_pid);
                if (hOld) {
                    WaitForSingleObject(hOld, timeout_ms);
                    CloseHandle(hOld);
                }
                handle_ = CreateMutexW(nullptr, TRUE, mutex_name);
                if (handle_ && GetLastError() != ERROR_ALREADY_EXISTS) {
                    owned_ = true;
                }
            }
            // Fail open if OS refuses mutex creation (never silently drop an elevated launch)
            return true;
        }

        if (err != ERROR_ALREADY_EXISTS) {
            owned_ = true;
            return true;
        }

        if (!wait_for_handoff) {
            CloseHandle(handle_);
            handle_ = nullptr;
            return false;
        }

        // Wait cleanly for the exiting previous instance to call ReleaseMutex() or terminate
        const DWORD wr = WaitForSingleObject(handle_, timeout_ms);
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
            owned_ = true;
            return true;
        }

        CloseHandle(handle_);
        handle_ = nullptr;
        return false;
    }

    void release() noexcept {
        if (handle_) {
            if (owned_) {
                ReleaseMutex(handle_);
                owned_ = false;
            }
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

private:
    HANDLE handle_ = nullptr;
    bool   owned_  = false;
};

} // namespace hs
