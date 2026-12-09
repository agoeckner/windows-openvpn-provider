// The VPN profile's CustomConfiguration envelope for an .ovpn profile.
//
// Windows only accepts well-formed XML there, so the .ovpn text is stored as CDATA:
//   <OpenVPN><![CDATA[ ...profile... ]]></OpenVPN>
// A "]]>" inside the profile is split across two CDATA sections. At connect time the platform
// injects <ConnectionDetails>...</ConnectionDetails> into the root element, so readers must
// ignore unknown child elements (see docs/FINDINGS.md and the WireGuard report).
#pragma once

#include <string>

namespace ovpn::config {

constexpr const char *kRootElement = "OpenVPN";

enum class State
{
    Ok,      // profile text extracted
    Missing, // no profile stored yet (empty field, or <OpenVPN/> placeholder from Settings)
    Invalid  // not XML we understand
};

struct Extracted
{
    State state = State::Missing;
    std::string profile; // the .ovpn text when state == Ok
    std::string error;   // when state == Invalid
};

// Extracts the profile from a CustomConfiguration string.
Extracted extract(const std::string &xml);

// Wraps .ovpn text into the envelope.
std::string wrap(const std::string &profile);

} // namespace ovpn::config
