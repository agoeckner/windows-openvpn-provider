// Plain C exports for the management app (P/Invoke), so the app and the plug-in share one
// profile parser (openvpn3) and one CustomConfiguration envelope. All strings are UTF-16.
//
// Return codes: 0 OK, 1 invalid / not found, 2 missing (extract only), -1 bad arguments,
// -2 output buffer too small. Every export catches everything.

#include "config_xml.hpp"
#include "diag.hpp"
#include "session.hpp"

#include <windows.h>

#include <regex>
#include <string>

namespace {

int copy_out(const std::wstring &s, wchar_t *out, int out_chars)
{
    if (static_cast<size_t>(out_chars) < s.size() + 1)
        return -2;
    std::memcpy(out, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
    return 0;
}

std::string line_value(std::string v)
{
    for (char &c : v)
        if (c == '\n' || c == '\r')
            c = ' ';
    return v;
}

} // namespace

// Validates an .ovpn profile. Output: "key=value\n" lines: ok, error, remote_host, remote_port,
// proto, needs_credentials, profile_name, userlocked_username, redirect_gateway.
extern "C" int __stdcall ovpn_check_config(const wchar_t *profile, wchar_t *out, int out_chars) noexcept
{
    try
    {
        if (!profile || !out || out_chars <= 0)
            return -1;
        const std::string p = ovpn::diag::narrow(profile);
        const ovpn::ProfileInfo info = ovpn::evaluate_profile(p);
        // A client-side redirect-gateway is only a hint for the app's split-tunneling default.
        static const std::regex rg(R"((^|\n)[ \t]*redirect-gateway\b)");
        const bool redirect = std::regex_search(p, rg);
        std::string r;
        r += "ok=" + std::string(info.ok ? "1" : "0") + "\n";
        r += "error=" + line_value(info.error) + "\n";
        r += "remote_host=" + line_value(info.remote_host) + "\n";
        r += "remote_port=" + line_value(info.remote_port) + "\n";
        r += std::string("proto=") + (info.proto == ovpn::Proto::Tcp ? "tcp" : "udp") + "\n";
        r += "needs_credentials=" + std::string(info.needs_credentials ? "1" : "0") + "\n";
        r += "profile_name=" + line_value(info.profile_name) + "\n";
        r += "userlocked_username=" + line_value(info.userlocked_username) + "\n";
        r += "redirect_gateway=" + std::string(redirect ? "1" : "0") + "\n";
        const int rc = copy_out(ovpn::diag::widen(r), out, out_chars);
        return rc != 0 ? rc : (info.ok ? 0 : 1);
    }
    catch (...)
    {
        return -1;
    }
}

// Wraps .ovpn text into the CustomConfiguration envelope. server_routing != 0: routing follows
// the server's redirect-gateway instead of the profile's SplitTunneling flag.
extern "C" int __stdcall ovpn_wrap_config(const wchar_t *profile, int server_routing, wchar_t *out, int out_chars) noexcept
{
    try
    {
        if (!profile || !out || out_chars <= 0)
            return -1;
        return copy_out(ovpn::diag::widen(ovpn::config::wrap(ovpn::diag::narrow(profile), server_routing != 0)), out, out_chars);
    }
    catch (...)
    {
        return -1;
    }
}

// Extracts .ovpn text from a CustomConfiguration. On invalid input, out receives the reason.
// *server_routing receives 1 if routing follows the server's redirect-gateway, else 0.
extern "C" int __stdcall ovpn_extract_config(const wchar_t *xml, int *server_routing, wchar_t *out, int out_chars) noexcept
{
    try
    {
        if (!xml || !server_routing || !out || out_chars <= 0)
            return -1;
        const auto ex = ovpn::config::extract(ovpn::diag::narrow(xml));
        *server_routing = ex.server_routing ? 1 : 0;
        switch (ex.state)
        {
        case ovpn::config::State::Ok:
        {
            const int rc = copy_out(ovpn::diag::widen(ex.profile), out, out_chars);
            return rc;
        }
        case ovpn::config::State::Missing:
            copy_out(L"", out, out_chars);
            return 2;
        default:
        {
            const int rc = copy_out(ovpn::diag::widen(ex.error), out, out_chars);
            return rc != 0 ? rc : 1;
        }
        }
    }
    catch (...)
    {
        return -1;
    }
}
