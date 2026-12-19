#include <catch2/catch_test_macros.hpp>

#include "config_xml.hpp"

using namespace ovpn::config;

TEST_CASE("wrap and extract round-trip")
{
    const std::string p = "client\nremote vpn.example.net 1194\n<ca>\n-----BEGIN CERTIFICATE-----\nabc\n</ca>\n";
    const auto e = extract(wrap(p));
    REQUIRE(e.state == State::Ok);
    CHECK(e.profile == p);
}

TEST_CASE("profile containing ]]> survives")
{
    const std::string p = "a]]>b]]>]]>c";
    const std::string x = wrap(p);
    CHECK(x.find("]]>b") == std::string::npos); // never a raw terminator inside a section
    const auto e = extract(x);
    REQUIRE(e.state == State::Ok);
    CHECK(e.profile == p);
}

TEST_CASE("platform-injected ConnectionDetails is ignored")
{
    const std::string x = "<OpenVPN><![CDATA[client\n]]><ConnectionDetails><ConnectionType>API CONNECT</ConnectionType>"
                          "<Attempts>1</Attempts></ConnectionDetails></OpenVPN>";
    const auto e = extract(x);
    REQUIRE(e.state == State::Ok);
    CHECK(e.profile == "client\n");
}

TEST_CASE("ConnectionDetails before the CDATA, with XML declaration and whitespace")
{
    const std::string x = "<?xml version=\"1.0\"?>\n<OpenVPN>\n  <ConnectionDetails><Attempts>2</Attempts></ConnectionDetails>\n"
                          "  <![CDATA[dev tun]]>\n</OpenVPN>\n";
    const auto e = extract(x);
    REQUIRE(e.state == State::Ok);
    CHECK(e.profile == "dev tun");
}

TEST_CASE("CDATA nested in a child element is not the profile")
{
    const auto e = extract("<OpenVPN><Other><![CDATA[nope]]></Other></OpenVPN>");
    CHECK(e.state == State::Missing);
}

TEST_CASE("missing profiles")
{
    CHECK(extract("").state == State::Missing);
    CHECK(extract("   ").state == State::Missing);
    CHECK(extract("<OpenVPN/>").state == State::Missing);
    CHECK(extract("<OpenVPN></OpenVPN>").state == State::Missing);
    CHECK(extract("<OpenVPN><![CDATA[  \n ]]></OpenVPN>").state == State::Missing);
    CHECK(extract("<OpenVPN><ConnectionDetails><Attempts>1</Attempts></ConnectionDetails></OpenVPN>").state == State::Missing);
}

TEST_CASE("invalid envelopes")
{
    CHECK(extract("client\nremote x 1194").state == State::Invalid);
    CHECK(extract("<WireGuard><![CDATA[x]]></WireGuard>").state == State::Invalid);
    CHECK(extract("<OpenVPN><![CDATA[x</OpenVPN>").state == State::Invalid);
    CHECK(extract("<OpenVPN><![CDATA[x]]>").state == State::Invalid);
    CHECK(extract("<OpenVPN/><OpenVPN/>").state == State::Invalid);
}

TEST_CASE("routing mode round-trips")
{
    const std::string p = "client\nremote vpn.example.net 1194\n";
    const auto plain = extract(wrap(p));
    REQUIRE(plain.state == State::Ok);
    CHECK_FALSE(plain.server_routing);
    CHECK(plain.profile == p);

    const std::string x = wrap(p, true);
    CHECK(x.find("<Routing>server</Routing>") != std::string::npos);
    const auto server = extract(x);
    REQUIRE(server.state == State::Ok);
    CHECK(server.server_routing);
    CHECK(server.profile == p);
}

TEST_CASE("routing mode survives platform-injected ConnectionDetails")
{
    const auto e = extract("<OpenVPN><ConnectionDetails><ConnectionType>RECONNECT</ConnectionType></ConnectionDetails>"
                           "<Routing>server</Routing><![CDATA[client\n]]></OpenVPN>");
    REQUIRE(e.state == State::Ok);
    CHECK(e.server_routing);
    CHECK(e.profile == "client\n");
}

TEST_CASE("routing mode is read only from the root's own Routing element")
{
    CHECK_FALSE(extract("<OpenVPN><Routing>profile</Routing><![CDATA[x]]></OpenVPN>").server_routing);
    CHECK_FALSE(extract("<OpenVPN><Other><Routing>server</Routing></Other><![CDATA[x]]></OpenVPN>").server_routing);
    CHECK_FALSE(extract("<OpenVPN><![CDATA[<Routing>server</Routing>]]></OpenVPN>").server_routing);
    CHECK(extract("<OpenVPN><Routing> server </Routing><![CDATA[x]]></OpenVPN>").server_routing);
    CHECK(extract("<OpenVPN><Routing><![CDATA[server]]></Routing><![CDATA[x]]></OpenVPN>").server_routing);
}
