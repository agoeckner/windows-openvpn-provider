#include "config_xml.hpp"

#include <cctype>

namespace ovpn::config {

namespace {

bool starts_with(const std::string &s, size_t pos, const char *lit)
{
    return s.compare(pos, std::char_traits<char>::length(lit), lit) == 0;
}

std::string trim(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

// Reads an element name starting at pos (just after '<' or '</').
std::string read_name(const std::string &s, size_t pos)
{
    size_t e = pos;
    while (e < s.size() && !std::isspace(static_cast<unsigned char>(s[e])) && s[e] != '>' && s[e] != '/')
        ++e;
    return s.substr(pos, e - pos);
}

} // namespace

Extracted extract(const std::string &xml)
{
    Extracted r;
    if (trim(xml).empty())
        return r; // Missing

    int depth = 0;
    bool seen_root = false;
    bool root_closed = false;
    std::string root_name;
    std::string child_name; // the open element directly under the root
    std::string profile;
    std::string routing;
    size_t i = 0;
    const size_t n = xml.size();

    auto invalid = [&](const std::string &why) {
        Extracted e;
        e.state = State::Invalid;
        e.error = why;
        return e;
    };

    while (i < n)
    {
        if (xml[i] != '<')
        {
            // Character data outside CDATA. Only whitespace is meaningful-free here.
            if (depth == 0 && !std::isspace(static_cast<unsigned char>(xml[i])))
                return invalid("text outside the root element");
            if (depth == 2 && child_name == kRoutingElement)
                routing += xml[i];
            ++i;
            continue;
        }
        if (starts_with(xml, i, "<![CDATA["))
        {
            const size_t start = i + 9;
            const size_t end = xml.find("]]>", start);
            if (end == std::string::npos)
                return invalid("unterminated CDATA section");
            if (depth == 1)
                profile.append(xml, start, end - start);
            else if (depth == 2 && child_name == kRoutingElement)
                routing.append(xml, start, end - start);
            i = end + 3;
            continue;
        }
        if (starts_with(xml, i, "<!--"))
        {
            const size_t end = xml.find("-->", i + 4);
            if (end == std::string::npos)
                return invalid("unterminated comment");
            i = end + 3;
            continue;
        }
        if (starts_with(xml, i, "<?") || starts_with(xml, i, "<!"))
        {
            const size_t end = xml.find('>', i);
            if (end == std::string::npos)
                return invalid("unterminated declaration");
            i = end + 1;
            continue;
        }
        const size_t close = xml.find('>', i);
        if (close == std::string::npos)
            return invalid("unterminated tag");
        if (xml[i + 1] == '/')
        {
            if (depth == 0)
                return invalid("unbalanced end tag");
            --depth;
            if (depth == 1)
                child_name.clear();
            if (depth == 0)
            {
                if (read_name(xml, i + 2) != root_name)
                    return invalid("mismatched root end tag");
                root_closed = true;
            }
        }
        else
        {
            const bool self_closing = xml[close - 1] == '/';
            const std::string name = read_name(xml, i + 1);
            if (depth == 1 && !self_closing)
                child_name = name;
            if (depth == 0)
            {
                if (seen_root)
                    return invalid("more than one root element");
                seen_root = true;
                root_name = name;
                if (self_closing)
                    root_closed = true;
            }
            if (!self_closing)
                ++depth;
        }
        i = close + 1;
    }

    if (!seen_root || !root_closed || depth != 0)
        return invalid("incomplete XML");
    if (root_name != kRootElement)
        return invalid("root element is <" + root_name + ">, expected <" + kRootElement + ">");
    r.server_routing = trim(routing) == kRoutingServer;
    if (trim(profile).empty())
        return r; // Missing: placeholder such as <OpenVPN/>
    r.state = State::Ok;
    r.profile = profile;
    return r;
}

std::string wrap(const std::string &profile, bool server_routing)
{
    std::string out = std::string("<") + kRootElement + ">";
    if (server_routing)
        out += std::string("<") + kRoutingElement + ">" + kRoutingServer + "</" + kRoutingElement + ">";
    out += "<![CDATA[";
    size_t pos = 0;
    while (true)
    {
        const size_t hit = profile.find("]]>", pos);
        if (hit == std::string::npos)
        {
            out.append(profile, pos, std::string::npos);
            break;
        }
        // Split "]]>" as "]]" + ">" across two sections.
        out.append(profile, pos, hit + 2 - pos);
        out += "]]><![CDATA[";
        pos = hit + 2;
    }
    out += "]]></";
    out += kRootElement;
    out += ">";
    return out;
}

} // namespace ovpn::config
