// evaluate_profile: the client-certificate rules (see client_cert_policy in src/core/session.cpp).
#include <catch2/catch_test_macros.hpp>

#include "session.hpp"

#include <string>

namespace {

const std::string kBase = "client\ndev tun\nproto udp\nremote vpn.example.net 1194\n"
                          "<ca>\n-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n</ca>\n";
const std::string kCert = "<cert>\n-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n</cert>\n";
const std::string kKey = "<key>\n-----BEGIN PRIVATE KEY-----\nMIIB\n-----END PRIVATE KEY-----\n</key>\n";

} // namespace

TEST_CASE("certificate and key: usable, no credentials needed")
{
    const auto r = ovpn::evaluate_profile(kBase + kCert + kKey);
    INFO(r.error);
    CHECK(r.ok);
    CHECK_FALSE(r.needs_credentials);
}

TEST_CASE("username/password only (no cert, no key): usable, like OpenVPN 2")
{
    const auto r = ovpn::evaluate_profile(kBase + "auth-user-pass\n");
    INFO(r.error);
    CHECK(r.ok);
    CHECK(r.needs_credentials);
}

TEST_CASE("certificate, key and username/password: usable")
{
    const auto r = ovpn::evaluate_profile(kBase + kCert + kKey + "auth-user-pass\n");
    INFO(r.error);
    CHECK(r.ok);
    CHECK(r.needs_credentials);
}

TEST_CASE("profiles that need a key store are rejected with a reason")
{
    struct Case
    {
        std::string extra, expect;
    };
    const Case cases[] = {
        {"auth-user-pass\n", ""},
        {"", "no way to sign in"},
        {kCert + "auth-user-pass\n", "no private key"},
        {kKey + "auth-user-pass\n", "no client certificate (cert)"},
        {"pkcs12 client.p12\nauth-user-pass\n", "pkcs12"},
        {"cryptoapicert \"SUBJ:me\"\nauth-user-pass\n", "cryptoapicert"},
        {"setenv EXTERNAL_PKI 1\nauth-user-pass\n", "external private key"},
    };
    for (const auto &c : cases)
    {
        const auto r = ovpn::evaluate_profile(kBase + c.extra);
        INFO(c.extra << " -> " << r.error);
        if (c.expect.empty())
            CHECK(r.ok);
        else
        {
            CHECK_FALSE(r.ok);
            CHECK(r.error.find(c.expect) != std::string::npos);
        }
    }
}

TEST_CASE("setenv CLIENT_CERT 0 keeps working")
{
    const auto r = ovpn::evaluate_profile(kBase + "setenv CLIENT_CERT 0\nauth-user-pass\n");
    INFO(r.error);
    CHECK(r.ok);
}
