// Phase 0 (h): proves openvpn3 core compiles with the external tun/transport factories,
// links statically, and runs inside the app container. Not production code.
// Same include order as openvpn3's test/ovpncli/cli.cpp.
#define OPENVPN_LOG_GLOBAL
#include <openvpn/log/logbasesimple.hpp>
#define OPENVPN_CORE_API_VISIBILITY_HIDDEN
#include <client/ovpncli.cpp>

#include <string>

std::string ovpn3_probe(const std::string &profile)
{
    using namespace openvpn::ClientAPI;
    Config cfg;
    cfg.content = profile;
    OpenVPNClientHelper helper;
    const EvalConfig ev = helper.eval_config(cfg);
    std::string r = "openvpn3 " + OpenVPNClientHelper::platform() + " / " + OpenVPNClientHelper::copyright().substr(0, 40);
    r += " | error=" + std::to_string(ev.error) + " msg='" + ev.message + "' remote=" + ev.remoteHost + ":" + ev.remotePort + "/" +
         ev.remoteProto + " autologin=" + std::to_string(ev.autologin);
    return r;
}
