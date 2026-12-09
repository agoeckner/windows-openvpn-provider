#include "diag.hpp"

#include <windows.h>
#include <TraceLoggingProvider.h>

#include <winrt/Windows.Storage.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>

TRACELOGGING_DEFINE_PROVIDER(g_provider, "OvpnPlugin",
                             (0xd93c78f2, 0xf337, 0x4898, 0xac, 0x2e, 0x3d, 0x1d, 0x6d, 0x3b, 0x43, 0xa5));

namespace ovpn::diag {

namespace {
std::mutex g_mutex;
std::filesystem::path g_dir;
bool g_registered = false;
constexpr std::uintmax_t kMaxLogBytes = 4 * 1024 * 1024;

const std::filesystem::path &dir()
{
    if (g_dir.empty())
    {
        try
        {
            g_dir = std::filesystem::path(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path().c_str());
        }
        catch (...)
        {
            wchar_t tmp[MAX_PATH];
            GetTempPathW(MAX_PATH, tmp);
            g_dir = tmp;
        }
    }
    return g_dir;
}

void write_atomic(const std::filesystem::path &path, const std::string &content)
{
    const auto tmp = std::filesystem::path(path).concat(L".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << content;
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}
} // namespace

void init()
{
    std::lock_guard lk(g_mutex);
    if (!g_registered)
    {
        TraceLoggingRegister(g_provider); // never unregistered: the DLL stays loaded
        g_registered = true;
    }
}

void log(const std::string &line)
{
    TraceLoggingWrite(g_provider, "Log", TraceLoggingUtf8String(line.c_str(), "Message"));
    try
    {
        std::lock_guard lk(g_mutex);
        const auto path = dir() / L"plugin.log";
        std::error_code ec;
        if (std::filesystem::file_size(path, ec) > kMaxLogBytes && !ec)
            std::filesystem::rename(path, dir() / L"plugin.log.1", ec);
        SYSTEMTIME st;
        GetLocalTime(&st);
        char prefix[64];
        std::snprintf(prefix, sizeof prefix, "%04u-%02u-%02u %02u:%02u:%02u.%03u [%5lu] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                      st.wSecond, st.wMilliseconds, GetCurrentThreadId());
        std::ofstream f(path, std::ios::app | std::ios::binary);
        // Multi-line messages (openvpn3 option dumps) are indented under one timestamp.
        std::string body;
        body.reserve(line.size());
        for (char c : line)
        {
            body += c;
            if (c == '\n')
                body += "    ";
        }
        f << prefix << body << "\r\n";
    }
    catch (...)
    {
    }
}

void write_status(bool ok, const std::string &message, const std::string &notes)
{
    TraceLoggingWrite(g_provider, "ConnectResult", TraceLoggingBool(ok, "Ok"), TraceLoggingUtf8String(message.c_str(), "Message"));
    try
    {
        std::string content = ok ? "ok\n" : "error\n" + message + "\n";
        if (!notes.empty())
            content += notes;
        std::lock_guard lk(g_mutex);
        write_atomic(dir() / L"last-connect.txt", content);
    }
    catch (...)
    {
    }
}

std::wstring widen(const std::string &s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring &w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

} // namespace ovpn::diag
