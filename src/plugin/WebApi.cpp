// XPTemporal - write one dataref through X-Plane's own Web API (http://127.0.0.1:8086/api/v3).
//
// Why: X-Plane refuses plugin writes to the art control sim/private/controls/fsr/enable
// ("not supported"), but its Web API may write it. The Web API is served from X-Plane's main
// loop (about one request per frame), so a request made on the main thread would block the sim:
// every request runs on a worker thread here and the caller only polls the result.
#include "WebApi.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace webapi {
namespace {

std::mutex g_mx;
std::condition_variable g_cv;
std::thread g_thread;
bool g_quit = false;
bool g_havePending = false;
std::string g_pendingName;
double g_pendingValue = 0;
std::atomic<int> g_state{0};  // 0 idle, 1 busy, 2 last write ok, -1 last write failed
int g_port = 8086;
std::string g_lastError;

// Exit without stop() (no XPluginDisable): detach instead of std::terminate in ~thread.
struct ExitGuard {
    ~ExitGuard() {
        if (g_thread.joinable()) g_thread.detach();
    }
} g_exitGuard;

// One HTTP request; returns the status code (0 = no connection) and the body.
int request(const wchar_t* verb, const std::wstring& path, const std::string& body, std::string& out) {
    out.clear();
    HINTERNET s = WinHttpOpen(L"XPTemporal", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return 0;
    WinHttpSetTimeouts(s, 2000, 2000, 5000, 5000);
    int status = 0;
    if (HINTERNET c = WinHttpConnect(s, L"127.0.0.1", (INTERNET_PORT)g_port, 0)) {
        if (HINTERNET r = WinHttpOpenRequest(c, verb, path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0)) {
            const wchar_t* hdr = L"Content-Type: application/json\r\nAccept: application/json\r\n";
            if (WinHttpSendRequest(r, hdr, (DWORD)-1L, body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(),
                                   (DWORD)body.size(), 0) &&
                WinHttpReceiveResponse(r, nullptr)) {
                DWORD code = 0, len = sizeof(code);
                WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
                status = (int)code;
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(r, &avail) && avail > 0) {
                    std::string chunk(avail, '\0');
                    DWORD got = 0;
                    if (!WinHttpReadData(r, &chunk[0], avail, &got) || got == 0) break;
                    out.append(chunk.data(), got);
                    if (out.size() > 65536) break;
                }
            }
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return status;
}

// dataref name -> Web API id (cached; ids stay valid for the session)
std::string g_idName;
long long g_id = -1;
long long lookupId(const std::string& name) {
    if (name == g_idName && g_id >= 0) return g_id;
    std::string body;
    std::wstring path = L"/api/v3/datarefs?filter%5Bname%5D=";
    for (char ch : name) path += (wchar_t)ch;
    const int st = request(L"GET", path, "", body);
    if (st != 200) { g_lastError = "lookup HTTP " + std::to_string(st); return -1; }
    const size_t at = body.find("\"id\":");
    if (at == std::string::npos) { g_lastError = "dataref not listed"; return -1; }
    g_id = _strtoi64(body.c_str() + at + 5, nullptr, 10);
    g_idName = name;
    return g_id;
}

void worker() {
    for (;;) {
        std::string name;
        double value;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            g_cv.wait(lk, [] { return g_quit || g_havePending; });
            if (g_quit) return;
            name = g_pendingName;
            value = g_pendingValue;
            g_havePending = false;
        }
        bool ok = false;
        const long long id = lookupId(name);
        if (id >= 0) {
            char json[64];
            snprintf(json, sizeof(json), "{\"data\":%g}", value);
            std::string body;
            const int st = request(L"PATCH", L"/api/v3/datarefs/" + std::to_wstring(id) + L"/value", json, body);
            ok = st >= 200 && st < 300;
            if (!ok) g_lastError = "write HTTP " + std::to_string(st) + " " + body.substr(0, 120);
        }
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_havePending) g_state = ok ? 2 : -1;  // a newer request keeps the state busy
    }
}

}  // namespace

void start(int port) {
    if (g_thread.joinable()) return;
    g_port = port > 0 ? port : 8086;
    g_quit = false;
    g_thread = std::thread(worker);
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_quit = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
}

void setDataref(const char* name, double value) {
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_pendingName = name;
        g_pendingValue = value;
        g_havePending = true;
        g_state = 1;
    }
    g_cv.notify_all();
}

int state() { return g_state.load(); }

std::string lastError() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_lastError;
}

}  // namespace webapi
