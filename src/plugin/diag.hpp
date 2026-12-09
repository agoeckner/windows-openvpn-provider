// Diagnostics for the plug-in: a rotating log file in the package's LocalFolder (readable by
// the app and by developers), ETW TraceLogging events, and the last-connect status file.
#pragma once

#include <string>

namespace ovpn::diag {

// ETW provider "OvpnPlugin" {d93c78f2-f337-4898-ac2e-3d1d6d3b43a5}. Capture with:
//   logman create trace ovpn -p "{d93c78f2-f337-4898-ac2e-3d1d6d3b43a5}" -o ovpn.etl -ets
void init();

void log(const std::string &line);

// Writes LocalFolder\last-connect.txt: "ok" or "error\n<message>", plus optional notes
// (one per line, prefixed "note: ") that the app shows to the user.
void write_status(bool ok, const std::string &message, const std::string &notes = {});

// UTF-8 <-> UTF-16 for WinRT strings.
std::wstring widen(const std::string &s);
std::string narrow(const std::wstring &s);

} // namespace ovpn::diag
