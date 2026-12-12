#include <windows.h>

#include <cstdio>
#include <cstring>

static HANDLE gParkSignal;
static HANDLE gEventThreadReady;
static DWORD gEventThreadId;

static DWORD WINAPI ParkedThread(LPVOID)
{
    // Block forever on a private event.
    HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    WaitForSingleObject(hEvent, INFINITE);
    return 0;
}

static DWORD WINAPI TransientWorkerThread(LPVOID)
{
    OutputDebugStringA("attach_pause: background event");
    return 0;
}

static DWORD WINAPI EventTriggerThread(LPVOID)
{
    // Wait on a message queue (NtUserGetMessage) rather than NtWaitForSingleObject
    // so waking this thread does not hit a pause breakpoint placed on the blocked
    // main thread.
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    gEventThreadId = GetCurrentThreadId();
    SetEvent(gEventThreadReady);

    while(GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if(msg.message == WM_APP)
            CloseHandle(CreateThread(nullptr, 0, TransientWorkerThread, nullptr, 0, nullptr));
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static DWORD WINAPI SignaledParkedThread(LPVOID)
{
    // After the driver signals (post-attach), produce a debug event so this
    // thread becomes the debugger's active thread, then block forever.
    WaitForSingleObject(gParkSignal, INFINITE);
    OutputDebugStringA("attach_pause: parking");
    return ParkedThread(nullptr);
}

int main(int argc, char** argv)
{
    // In block mode every thread (including the main thread) blocks forever,
    // so a pause is only possible with a break-in thread.
    bool blockMode = argc > 1 && std::strcmp(argv[1], "block") == 0;
    bool blockEventsMode = argc > 1 && std::strcmp(argv[1], "block-events") == 0;

    // Create the message queue before signaling readiness.
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);

    gParkSignal = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, SignaledParkedThread, nullptr, 0, nullptr));
    for(int i = 0; i < 4; i++)
        CloseHandle(CreateThread(nullptr, 0, ParkedThread, nullptr, 0, nullptr));

    if(blockEventsMode)
    {
        gEventThreadReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, EventTriggerThread, nullptr, 0, nullptr));
        WaitForSingleObject(gEventThreadReady, INFINITE);
        std::printf("ready %lu %lu %lu\n", GetCurrentProcessId(), GetCurrentThreadId(), gEventThreadId);
    }
    else
    {
        std::printf("ready %lu %lu\n", GetCurrentProcessId(), GetCurrentThreadId());
    }
    std::fflush(stdout);

    if(blockEventsMode)
    {
        // Block the main thread on NtDelayExecution rather than
        // NtWaitForSingleObject so background thread creation/exit does not
        // share the main thread's syscall return address and hit the pause BP.
        Sleep(INFINITE);
        return 0;
    }

    if(blockMode)
        return (int)ParkedThread(nullptr); // the driver terminates the process

    // Pump messages like the main thread of a GUI application. The pause
    // command wakes this loop up with WM_NULL; the driver stops it with WM_QUIT
    // and triggers the signaled thread with WM_APP.
    while(GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if(msg.message == WM_APP)
            SetEvent(gParkSignal);
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
