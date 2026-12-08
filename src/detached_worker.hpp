#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace loom_ai {
// Wuwe's plan and team runners publish completion before the detached native
// executor exits. The coordinator owns this record and waits off the Qt thread.
class DetachedWorker {
public:
    DetachedWorker() = default;
    DetachedWorker(const DetachedWorker&) = delete;
    DetachedWorker& operator=(const DetachedWorker&) = delete;

    bool retainCurrent()
    {
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread_,
                            SYNCHRONIZE, FALSE, 0)) return true;
        unretainedId_ = GetCurrentThreadId();
        FILETIME exit, kernel, user;
        GetThreadTimes(GetCurrentThread(), &creation_, &exit, &kernel, &user);
        return false;
    }

    ~DetachedWorker()
    {
        if (unretainedId_) {
            for (;;) {
                HANDLE thread = OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, unretainedId_);
                if (thread) {
                    FILETIME created, exit, kernel, user;
                    if (!GetThreadTimes(thread, &created, &exit, &kernel, &user) ||
                        !(creation_.dwLowDateTime || creation_.dwHighDateTime) ||
                        CompareFileTime(&creation_, &created) == 0)
                        WaitForSingleObject(thread, INFINITE);
                    CloseHandle(thread);
                    break;
                }
                if (GetLastError() == ERROR_INVALID_PARAMETER) break;
                Sleep(1);
            }
        } else if (thread_) {
            WaitForSingleObject(thread_, INFINITE);
            CloseHandle(thread_);
        }
    }
private:
    HANDLE thread_ = nullptr;
    DWORD unretainedId_ = 0;
    FILETIME creation_{};
};
}
