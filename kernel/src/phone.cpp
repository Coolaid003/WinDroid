#include "phone.hpp"

#include <cstdio>
#include <cstring>

#include "log.hpp"
#include "nt/power.hpp"
#include "nt/wifi.hpp"

namespace pn {

bool network_allowed_by_os() {
    if (!win32k::session_has(win32k::SLOT_PHONE)) return true;
    char kind[16] = {};
    {
        win32k::UserGuard g;
        std::sscanf(phone().network_line, "%15s", kind);
    }
    if (std::strcmp(kind, "none") == 0) return false;
    if (std::strcmp(kind, "wifi") == 0) return wifi_os_enabled();
    return true;
}

bool phone_line(const std::string& line) {
    if (line.size() < 2 || line[1] != ' ') return false;
    const char* text = line.c_str() + 2;
    Phone& p = phone();
    switch (line[0]) {
        case 'B': {
            i32 percent, plugged, charging;
            if (std::sscanf(text, "%d %d %d", &percent, &plugged, &charging) == 3) power_battery(percent, plugged, charging);
            return true;
        }
        case 'N': {
            win32k::UserGuard g;
            if (line.size() - 2 >= sizeof p.network_line || std::strcmp(p.network_line, text) == 0) return true;
            std::strcpy(p.network_line, text);
            ++p.network;
            break;
        }
        case 'Z': {
            win32k::UserGuard g;
            if (line.size() - 2 >= sizeof p.place) return true;
            std::strcpy(p.place, text);
            ++p.zone;
            break;
        }
        case 'W':  // it logs what may be said of it
            if (wifi_line(text)) p.changed.notify_all();
            return true;
        default: return false;
    }
    PN_INFO("[phone] %s", line.c_str());
    p.changed.notify_all();
    return true;
}

}  // namespace pn
