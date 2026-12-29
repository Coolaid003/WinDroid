// The Wi-Fi driver as Windows' WLAN service sees it (nwifi.sys: \\.\NativeWiFiP\{adapter}). The service, its settings page
// and the action centre are Windows' own; only what a radio would do is done here, and Android has the radio. So the
// networks around are those that Android sees, the network that Android uses can be joined at once, and any other only by
// Android, which asks the user.
//
// The requests are the native 802.11 ones of windot11.h, as wlanmsm.dll sends them. What is asked has {0} for input, what
// is set {1, value} and a status for output; the values have the structure of the OID of that name. What happens is told
// by reads that wait (Dot11MsmSecurityPacketParser): {u32 what, u32 bytes, bytes}.
#include "wifi.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "../boot.hpp"
#include "../fs.hpp"
#include "../log.hpp"
#include "../ke.hpp"
#include "../phone.hpp"
#include "../registry.hpp"
#include "../win32k/host.hpp"
#include "../win32k/window.hpp"
#include "afd.hpp"
#include "devices.hpp"
#include "ndis.hpp"
#include "nsi.hpp"

namespace pn {

namespace {

// ---- what Android tells -----------------------------------------------------------------------

enum Security : u8 { kOpen, kPassword, kEnterprise };

struct Network {
    bool here = false;  // the one that Android uses
    u8 security = kOpen;
    u8 length = 0, ssid[32] = {};
    i32 dbm = -50;
    u32 mhz = 2437;
    std::string name() const { return {reinterpret_cast<const char*>(ssid), length}; }
};

constexpr u32 kMost = 48;
enum JoinState : u32 { kJoinIdle = 0, kJoinAssociating = 1, kJoinConnected = 2 };
struct Air {  // of the session; the user lock guards it
    std::atomic<u32> news{0};
    std::atomic<u32> adapter{0};  // 1 Windows gets it, 2 it does not; 0 not known yet
    std::atomic<bool> user_wifi_on{true};
    std::atomic<u32> join_state{kJoinIdle};  // 0 idle (Ethernet fallback), 1 associating (draining msgs), 2 connected (Wi-Fi active)
    std::atomic<u32> join_epoch{0};
    std::atomic<u32> watcher_bump{0};
    std::atomic<u32> panel_back{0};
    u64 panel_opened[3] = {};
    bool told = false;  // by a line of the app's
    bool on = true;
    u32 count = 0;
    Network all[kMost];
};
Air& air() { return win32k::shared_state<Air>(win32k::SLOT_WIFI); }
u32 news() { return air().news + phone().network; }

bool ask_wifi_panel() {
    const u64 now = win32k::now_ms();
    {
        win32k::UserGuard g;
        Air& a = air();
        // Rate limit: at most 3 panel opens within 60 seconds (docs/research/10-wifi.md, section 9).
        if (a.panel_opened[0] && now - a.panel_opened[0] < 60'000) return false;
        a.panel_opened[0] = a.panel_opened[1];
        a.panel_opened[1] = a.panel_opened[2];
        a.panel_opened[2] = now;
    }
    PN_INFO("[wifi] asking Android to open Wi-Fi panel");
    return win32k::tell_display("W panel");
}

void reset_panel_budget() {
    win32k::UserGuard g;
    for (u64& t : air().panel_opened) t = 0;
}

void notify_network_change() {
    ++phone().network;
    phone().changed.notify_all();
}

struct Around {
    bool on = true;
    std::vector<Network> all;
    const Network* here() const {
        for (auto& n : all) if (n.here) return &n;
        return nullptr;
    }
};
Around around() {
    Around r;
    {
        win32k::UserGuard g;
        const Air& a = air();
        if (a.told) r.on = a.on, r.all.assign(a.all, a.all + a.count);
        // Android can be in a Wi-Fi network and use another one for the internet, mobile data for instance: that counts.
        const char* line = phone().network_line;
        if (*line && std::strncmp(line, "wifi", 4) != 0)
            for (Network& n : r.all) n.here = false;
    }
    // Android may use a network without the app being allowed to know which: it gets a name that says nothing.
    if (!r.here())
        for (const Interface& i : interfaces())
            if (i.type == 71 && i.up) {
                Network n;
                n.here = r.on = true, n.length = 5;
                std::memcpy(n.ssid, "Wi-Fi", 5);
                r.all.insert(r.all.begin(), n);
            }
    return r;
}

// An access point's address is none of Windows' business: its location service would send it to Microsoft. Windows tells
// access points apart by it, so there is one of the network's name, marked as one that nobody gave to a device.
void address_of(const std::string& ssid, u8 (&mac)[6]) {
    u64 h = 0xCBF29CE484222325;
    for (char c : ssid) h = (h ^ static_cast<u8>(c)) * 0x100000001B3;
    mac[0] = 2;
    std::memcpy(mac + 1, &h, 5);
}

// Windows' percent of a signal, -100 to -50 dBm.
u32 quality(i32 dbm) { return static_cast<u32>(std::clamp(dbm + 100, 0, 50) * 2); }

// ---- the structures of windot11.h -------------------------------------------------------------

struct Bytes : std::string {
    template <class T>
    Bytes& put(T v) { return append(reinterpret_cast<const char*>(&v), sizeof v), *this; }
    Bytes& raw(const void* p, size_t n) { return append(static_cast<const char*>(p), n), *this; }
    Bytes& zero(size_t n) { return append(n, '\0'), *this; }
    template <class T>
    void at(size_t where, T v) { std::memcpy(data() + where, &v, sizeof v); }
};

constexpr u32 kPort = 1;  // the one connection there is
constexpr u32 kPhys[] = {6 /*ERP: 802.11g*/, 7 /*HT: n*/, 8 /*VHT: ac*/};
u32 phy_of(const Network& n) { return n.mhz >= 5000 ? 2 : 1; }

// DOT11_PHY_ATTRIBUTES: what a radio of the kind can do. Only its kind and its rates are shown anywhere.
Bytes phy_attributes(u32 phy, bool on) {
    static constexpr u8 kRates[] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108};  // in 500 kbit/s
    Bytes b;
    b.put<u8>(0x80).put<u8>(1).put<u16>(0x444);
    b.put(kPhys[phy]).put<u8>(1).put<u8>(on).put<u8>(0).put<u8>(0).put<u32>(2346).put<u32>(1).put<u32>(1);
    b.zero(12);                // of the kind: nothing special
    b.put<u32>(1).put<u32>(100).zero(28);  // power levels, mW
    b.put<u32>(sizeof kRates);
    for (u32 i = 0; i < sizeof kRates; ++i) b.put(kRates[i]).put<u8>(0).put<u16>(kRates[i]);
    b.zero((126 - sizeof kRates) * 4);
    for (int twice : {0, 1}) b.raw(kRates, sizeof kRates).zero(255 - sizeof kRates), (void)twice;
    b.resize(0x444);
    return b;
}

// The elements of a network's beacon that Windows reads: the name, the rates, the channel, and the security, from which it
// knows whether to ask for a password. It does not know SAE (WPA3): that looks like WPA2 to it, for which it asks for a
// password just the same, and Android does the rest.
Bytes elements(const Network& n) {
    Bytes e;
    e.put<u8>(0).put(n.length).raw(n.ssid, n.length);
    static constexpr u8 kRates[] = {1, 8, 0x82, 0x84, 0x8B, 0x96, 0x24, 0x30, 0x48, 0x6C};
    e.raw(kRates, sizeof kRates);
    if (n.mhz < 5000) e.put<u8>(3).put<u8>(1).put(static_cast<u8>(n.mhz == 2484 ? 14 : (n.mhz - 2407) / 5));
    if (n.security != kOpen) {
        static constexpr u8 kRsn[] = {0x30, 20, 1, 0, 0, 0x0F, 0xAC, 4 /*CCMP*/, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC};
        // Whatever the network that is in use wants, Android has given it.
        e.raw(kRsn, sizeof kRsn).put<u8>(n.security == kEnterprise && !n.here ? 1 : 2).put<u16>(0);
    }
    return e;
}
u16 capability(const Network& n) { return n.security == kOpen ? 1 : 0x11; }  // an access point, with privacy

// DOT11_BSS_ENTRY
void add_network(Bytes& b, const Network& n) {
    const Bytes e = elements(n);
    u8 mac[6];
    address_of(n.name(), mac);
    b.put(phy_of(n)).put<u32>(n.mhz * 1000).zero(8).raw(mac, 6).zero(2).put<u32>(1 /*infrastructure*/);
    b.put(n.dbm).put(quality(n.dbm)).put<u8>(1).zero(1).put<u16>(100);
    const u64 now = system_time_100ns();
    b.put(now / 10).put(now).put(capability(n)).zero(2).put(static_cast<u32>(e.size())).append(e);
}

// ---- the adapter ------------------------------------------------------------------------------

// DOT11_ASSOC_STATUS
constexpr u32 kByWindows = 7 /*DISASSOCIATED_BY_OS*/, kAssociationLost = 0xC /*ROAMING_ASSOCIATION_LOST*/;
constexpr u32 kOver = 0x1000000;  // nwifi.sys' own: all ports are down, and no other access point is looked for

struct Opened {
    enum { Adapter, Android } what;  // the adapter for WlanSvc, or the file for pntwifi.dll
};
struct Radio : Opened {
    std::mutex mu;
    std::deque<std::string> messages;
    std::string wanted, joined;  // names; empty: none
    u8 bssid[6] = {};
    u32 mode = 4, phy = 0;
    u32 seen = 0;  // of the news
    u32 quality = 0;
    bool on[std::size(kPhys)] = {true, true, true};  // Windows' own switch, for each kind of radio
    bool android_on = true;                          // as Android had it last

    void message(u32 what, const std::string& data) {
        Bytes m;
        m.put(what).put(static_cast<u32>(data.size())).append(data);
        messages.push_back(m);
    }
    void turn(u32 i, bool to) {  // DOT11_PHY_STATE_PARAMETERS
        if (on[i] == to) return;
        on[i] = to;
        message(7, Bytes().put<u8>(0x80).put<u8>(1).put<u16>(0xC).put(i).put<u8>(1).put<u8>(to).zero(2));
    }
    void turn_all(bool to) {
        for (u32 i = 0; i < std::size(kPhys); ++i) turn(i, to);
    }
    void signal(u32 percent) {  // DOT11_LINK_QUALITY_PARAMETERS and one entry
        quality = percent;
        message(8, Bytes().put<u8>(0x80).put<u8>(1).put<u16>(0xC).put<u32>(1).put<u32>(0xC).raw(bssid, 6).put(static_cast<u8>(percent)));
    }
    // The port is down: {who, port, why (DOT11_ASSOC_STATUS), 0}
    void left(u32 why) {
        joined.clear();
        air().join_epoch.fetch_add(1, std::memory_order_acq_rel);
        air().join_state.store(kJoinIdle, std::memory_order_release);
        message(1, Bytes().raw(bssid, 6).zero(2).put(kPort).put(why).put<u32>(0));
    }
    // How joining went: {.., why not}
    void complete(u32 why) { message(9, Bytes().zero(0x10).put(why).zero(4)); }
    // What changed in the air since the last look.
    void look() {
        const u32 now = news();
        if (now == seen) return;
        seen = now;
        const Around a = around();
        if (a.on != android_on) {
            android_on = a.on;
            air().user_wifi_on.store(a.on, std::memory_order_release);
            turn_all(a.on);
        }
        if (joined.empty()) return;
        const Network* n = a.here();
        if (!n || n->name() != joined || !air().user_wifi_on.load(std::memory_order_acquire)) {
            left(kAssociationLost);  // and looks for another access point until Windows ends that
            notify_network_change();
        } else if (pn::quality(n->dbm) != quality) signal(pn::quality(n->dbm));
    }
    // The network is joined: {who, port, two flags} and DOT11_ASSOCIATION_COMPLETION_PARAMETERS, then the end.
    void association(const Network& n) {
        const bool secure = n.security != kOpen;
        joined = wanted;
        // Disconnect both adapters while WlanSvc drains association/security/signal messages;
        // wifi_read() promotes kJoinAssociating -> kJoinConnected 250 ms after the last message is read
        // so Wcmsvc always sees a clean disconnect -> connected transition after WlanSvc has its profile active.
        const u32 epoch = air().join_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
        air().join_state.store(kJoinAssociating, std::memory_order_release);
        address_of(joined, bssid);
        // What the station and the access point have said of themselves: Windows takes the cipher from there.
        const Bytes e = elements(n);
        const Bytes request = Bytes().put(capability(n)).put<u16>(10).raw(e.data(), e.size());
        const Bytes beacon = Bytes().zero(8).put<u16>(100).put(capability(n)).raw(e.data(), e.size());
        constexpr u32 kSize = 0x60;
        const u32 request_at = kSize + 4, beacon_at = request_at + static_cast<u32>(request.size());
        Bytes b;
        b.raw(bssid, 6).zero(2).put(kPort).put<u32>(0).put<u32>(0);
        b.put<u8>(0x80).put<u8>(2).put<u16>(kSize).raw(bssid, 6).zero(2).put<u32>(0 /*success*/).zero(4);
        b.put(request_at).put(static_cast<u32>(request.size())).zero(8 /*the answer*/).put(beacon_at).put(static_cast<u32>(beacon.size())).zero(8);
        b.put<u32>(secure ? 7 : 1).put<u32>(secure ? 4 : 0).put<u32>(secure ? 4 : 0);
        b.put(kSize).put<u32>(4);  // the list of radios in use
        b.put<u8>(0).put<u8>(1 /*bPortAuthorized*/).zero(2).put<u32>(0).put<u32>(0).put<u32>(0).put<u32>(0).put<u32>(0);
        b.put(phy_of(n)).append(request).append(beacon);
        message(0, b);
        complete(0);
        if (secure) {
            // The exchange of keys, which Windows leaves to the driver: it began, and it went well. {who, port, status, why}
            const Bytes who = Bytes().raw(bssid, 6).zero(2).put(kPort);
            message(0xA, who);
            message(0xB, Bytes().raw(who.data(), who.size()).put<u32>(0).put<u32>(0));
        }
        signal(pn::quality(n.dbm));
        // Watchdog: never leave the adapters disconnected for more than 2 seconds if WlanSvc stalls.
        std::thread([epoch] {
            ::usleep(2'000'000);
            u32 expected = kJoinAssociating;
            if (air().join_epoch.load(std::memory_order_acquire) == epoch &&
                air().join_state.compare_exchange_strong(expected, kJoinConnected, std::memory_order_acq_rel)) {
                logf("[wifi] association watchdog promoted Wi-Fi adapter to connected");
                notify_network_change();
            }
        }).detach();
    }
};
Radio& radio(const File& f) { return *std::static_pointer_cast<Radio>(f.state); }
// Whether Windows' settings are in front: an app that is not suspended. A scan is then for their page of networks, as
// Windows scans by itself only at the start and for the action centre.
bool settings_in_front() {
    ke::Guard g;
    for (const ke::Cell* p : ke::processes()) {
        if (p->end_by || p->ended || win32k::str(p->nt_path).find(u"\\SystemSettings.Phone.exe") == std::u16string::npos) continue;
        bool frozen = false;
        for (const ke::Job* j = p->job; j; j = j->parent) frozen |= j->frozen;
        if (!frozen) return true;
    }
    return false;
}

bool is(const File& f, decltype(Opened::what) what) { return f.state && std::static_pointer_cast<Opened>(f.state)->what == what; }

// After the request at hand has its answer: before that the service does not expect the news.
void tell_soon() {
    std::thread([] { ::usleep(50'000); retry_io(); }).detach();
}

NTSTATUS answer(const std::string& data, u64 out, u32 out_len, u64& info) {
    info = std::min<u64>(data.size(), out_len);
    std::memcpy(gp<void>(out), data.data(), info);
    return data.size() > out_len ? st::BUFFER_OVERFLOW : st::SUCCESS;
}

// What of the adapter can be asked. False: nothing is known of that.
bool query(Radio& r, u32 code, u32 out_len, Bytes& b) {
    switch (code) {
        case 0x12400C:  // DOT11_OPERATION_MODE_CAPABILITY: {0, version 2.0, buffers, extensible station}
            b.put<u32>(0).put<u32>(2).put<u32>(0).put<u32>(64).put<u32>(64).put<u32>(4);
            return true;
        case 0x12C328:  // table sizes: SSIDs for a scan, desired BSSIDs, SSIDs, excluded and exempted addresses, keys...
            for (u32 v : {4, 1, 1, 4, 32, 32, 4, 16, 16, 4, 0}) b.put(v);
            return true;
        case 0x124074:  // DOT11_SUPPORTED_PHY_TYPES
            b.put<u32>(std::size(kPhys)).put<u32>(std::size(kPhys));
            for (u32 v : kPhys) b.put(v);
            return true;
        case 0x124364: b = phy_attributes(r.phy, r.on[r.phy]); return true;
        case 0x12C010: b.put<u32>(0).put(r.mode); return true;
        case 0x124390: case 0x12C330: {  // DOT11_AUTH_CIPHER_PAIR_LIST: open and shared with and without WEP, WPA, WPA2
            static constexpr u32 kPairs[][2] = {{1, 0}, {1, 1}, {1, 5}, {1, 0x101}, {2, 1}, {2, 5}, {2, 0x101}, {3, 2}, {3, 4},
                                                {4, 2}, {4, 4}, {6, 2}, {6, 4}, {7, 2}, {7, 4}};
            b.put<u8>(0x80).put<u8>(1).put<u16>(0x14).put<u32>(std::size(kPairs)).put<u32>(std::size(kPairs));
            for (auto& p : kPairs) b.put(p[0]).put(p[1]);
            return true;
        }
        case 0x124106: {  // {bytes, bytes in all, networks}
            Bytes list;
            for (const Network& n : around().all) add_network(list, n);
            const bool fits = list.size() + 8 <= out_len;
            b.put(static_cast<u32>(fits ? list.size() : 0)).put(static_cast<u32>(list.size())).append(list);
            return true;
        }
        case 0x1240E4: b.raw(r.bssid, 6); return true;
        case 0x1240EC: b.put(static_cast<u32>(r.wanted.size())).append(r.wanted).resize(0x24); return true;
        case 0x1240F0: b.put<u32>(1); return true;                         // infrastructure
        case 0x12C1D4: b.put<u32>(r.on[r.phy]); return true;                     // the switch in Windows
        case 0x124360: b.put<u32>(1); return true;                         // a switch on the case
        case 0x12C334: b.put(r.phy); return true;
        case 0x1241F8: {
            const Around a = around();
            const Network* n = a.here();
            b.put<i32>(n ? n->dbm : -100);
            return true;
        }
        case 0x12C0B0: case 0x12C174: {                                    // channel, frequency
            const Around a = around();
            const Network* n = a.here();
            const u32 mhz = n ? n->mhz : 2437;
            b.put(code == 0x12C174 ? mhz : mhz >= 5000 ? (mhz - 5000) / 5 : (mhz - 2407) / 5);
            return true;
        }
        case 0x124054: b.raw(kHiddenMac, 6); return true;
        case 0x12852C: b.put<u32>(8).put<u32>(0); return true;              // {bytes, bands with a radio of their own}
        case 0x128530: b.put<u8>(0x80).put<u8>(1).put<u16>(8).put<u32>(0).zero(out_len > 8 ? out_len - 8 : 0); return true;  // virtual adapters
        // Power saving, other abilities, a number of virtual adapters, safe mode, all abilities once more: none.
        case 0x1284E8: case 0x124504: case 0x12C370: case 0x128528: b.zero(out_len); return true;
    }
    return false;
}

}  // namespace

bool has_wifi_adapter() { return air().adapter == 1; }
bool wifi_os_enabled() { return !win32k::session_has(win32k::SLOT_WIFI) || air().user_wifi_on.load(std::memory_order_acquire); }
bool wifi_is_joined() { return win32k::session_has(win32k::SLOT_WIFI) && air().adapter == 1 && air().user_wifi_on.load(std::memory_order_acquire) && air().join_state.load(std::memory_order_acquire) == kJoinConnected; }
bool wifi_is_associating() { return win32k::session_has(win32k::SLOT_WIFI) && air().adapter == 1 && air().join_state.load(std::memory_order_acquire) == kJoinAssociating; }

namespace {

std::vector<u8> reg_sz_bytes(const std::u16string& s) {
    std::vector<u8> out((s.size() + 1) * 2, 0);
    std::memcpy(out.data(), s.data(), s.size() * 2);
    return out;
}

std::vector<u8> reg_multi_sz_bytes(const std::vector<std::u16string>& list) {
    std::vector<u8> out;
    for (const auto& s : list) {
        const size_t at = out.size();
        out.resize(at + (s.size() + 1) * 2, 0);
        std::memcpy(out.data() + at, s.data(), s.size() * 2);
    }
    out.push_back(0);
    out.push_back(0);
    return out;
}

std::vector<std::u16string> parse_multi_sz(const RegValue* v) {
    std::vector<std::u16string> items;
    if (!v || v->data.size() < 2) return items;
    const size_t n = v->data.size() / 2;
    const auto* w = reinterpret_cast<const char16_t*>(v->data.data());
    size_t i = 0;
    while (i < n && w[i] != 0) {
        size_t j = i;
        while (j < n && w[j] != 0) ++j;
        items.emplace_back(w + i, j - i);
        i = j + 1;
    }
    return items;
}

bool ieq_u16(const std::u16string& a, const std::u16string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char16_t ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

// Auto-provisions the exact profiles/wifi.toml registry keys when pntwifi.dll is present on the drive
// (e.g. deployed from APK overlay onto an existing drive whose image had WlanSvc disabled).
void ensure_wifi_registry() {
    ResolvedPath rp;
    if (!nt_success(resolve_nt_path(u"\\SystemRoot\\System32\\pntwifi.dll", rp)) || !rp.exists) {
        logf("[wifi] ensure_wifi_registry: pntwifi.dll missing at System32");
        return;
    }

    RegistryLock lk;
    auto set_dword = [](RegNode& key, const std::u16string& name, u32 val) {
        reg_set_value(key, name, reg::REG_DWORD, reinterpret_cast<const u8*>(&val), 4);
    };
    auto set_sz = [](RegNode& key, const std::u16string& name, u32 type, const std::u16string& s) {
        auto b = reg_sz_bytes(s);
        reg_set_value(key, name, type, b.data(), b.size());
    };
    auto set_multi = [](RegNode& key, const std::u16string& name, const std::vector<std::u16string>& list) {
        auto b = reg_multi_sz_bytes(list);
        reg_set_value(key, name, reg::REG_MULTI_SZ, b.data(), b.size());
    };
    auto read_sz = [](const RegValue* v) -> std::u16string {
        if (!v || v->data.size() < 2) return {};
        std::u16string s(reinterpret_cast<const char16_t*>(v->data.data()), v->data.size() / 2);
        while (!s.empty() && s.back() == 0) s.pop_back();
        return s;
    };

    bool changed = false;
    std::shared_ptr<RegNode> wlan;
    if (nt_success(reg_open(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\WlanSvc", false, wlan))) {
        const RegValue* st = reg_value(*wlan, u"Start");
        if (!st || st->data.size() < 4 || st->data[0] >= 4) {
            set_dword(*wlan, u"Start", 2);
            changed = true;
        }
        const std::u16string want_img = u"%SystemRoot%\\system32\\svchost.exe -k netsvcs";
        if (!ieq_u16(read_sz(reg_value(*wlan, u"ImagePath")), want_img)) {
            set_sz(*wlan, u"ImagePath", reg::REG_EXPAND_SZ, want_img);
            changed = true;
        }
        auto deps = parse_multi_sz(reg_value(*wlan, u"DependOnService"));
        if (deps.size() != 1 || !ieq_u16(deps[0], u"RpcSs")) {
            set_multi(*wlan, u"DependOnService", {u"RpcSs"});
            changed = true;
        }
    }

    std::shared_ptr<RegNode> ux;
    bool made = false;
    if (nt_success(reg_create(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Control\\NetworkUxManager\\Windows.Networking.UX.Internal.WlanMediaManager",
                              0, u"", ux, made))) {
        const RegValue* act = reg_value(*ux, u"Active");
        if (!act || act->data.size() < 4 || act->data[0] != 1) {
            set_dword(*ux, u"Active", 1);
            changed = true;
        }
    }

    std::shared_ptr<RegNode> svc;
    if (nt_success(reg_create(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\pntwifi", 0, u"", svc, made))) {
        const RegValue* st = reg_value(*svc, u"Start");
        if (made || !st || st->data.size() < 4 || st->data[0] >= 4) {
            set_dword(*svc, u"Type", 0x20);
            set_dword(*svc, u"Start", 2);
            set_dword(*svc, u"ErrorControl", 1);
            set_sz(*svc, u"ImagePath", reg::REG_EXPAND_SZ, u"%SystemRoot%\\system32\\svchost.exe -k netsvcs");
            set_sz(*svc, u"ObjectName", reg::REG_SZ, u"LocalSystem");
            set_multi(*svc, u"DependOnService", {u"WlanSvc"});
            set_multi(*svc, u"RequiredPrivileges", {u"SeChangeNotifyPrivilege", u"SeImpersonatePrivilege"});
            changed = true;
        }
        std::shared_ptr<RegNode> params;
        if (nt_success(reg_create(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\pntwifi\\Parameters", 0, u"", params, made))) {
            if (made || !reg_value(*params, u"ServiceDll")) {
                set_sz(*params, u"ServiceDll", reg::REG_EXPAND_SZ, u"%SystemRoot%\\System32\\pntwifi.dll");
                changed = true;
            }
        }
    }

    std::shared_ptr<RegNode> svchost;
    if (nt_success(reg_open(u"\\REGISTRY\\MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Svchost", false, svchost))) {
        auto netsvcs = parse_multi_sz(reg_value(*svchost, u"netsvcs"));
        bool mod_net = false;
        for (const std::u16string& name : {std::u16string(u"WlanSvc"), std::u16string(u"pntwifi")}) {
            if (std::none_of(netsvcs.begin(), netsvcs.end(), [&](const auto& x) { return ieq_u16(x, name); })) {
                netsvcs.push_back(name);
                mod_net = true;
            }
        }
        if (mod_net) {
            set_multi(*svchost, u"netsvcs", netsvcs);
            changed = true;
        }
        auto lsnr = parse_multi_sz(reg_value(*svchost, u"LocalSystemNetworkRestricted"));
        const size_t before = lsnr.size();
        std::erase_if(lsnr, [](const auto& x) { return ieq_u16(x, u"WlanSvc"); });
        if (lsnr.size() != before) {
            set_multi(*svchost, u"LocalSystemNetworkRestricted", lsnr);
            changed = true;
        }
    }

    if (changed) {
        registry_flush();
        logf("[wifi] auto-configured WlanSvc (netsvcs) and pntwifi from overlay pntwifi.dll");
    }
}

}  // namespace

void wifi_init() {
    if (air().adapter) return;
    ensure_wifi_registry();
    auto may_start = [](const std::u16string& service) {
        std::shared_ptr<RegNode> key;
        if (!nt_success(reg_open(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\" + service, false, key))) return false;
        const RegValue* v = reg_value(*key, u"Start");
        constexpr u8 kDisabled = 4;
        return v && v->data.size() >= 4 && v->data[0] < kDisabled;
    };
    const char* wish = std::getenv("POCKETNT_WIFI");  // for tests: 1 or 0, whatever the drive has
    const bool yes = wish ? *wish == '1' : may_start(u"WlanSvc") && may_start(u"pntwifi");
    air().adapter = yes ? 1 : 2;
    if (yes) announce_adapters();
    logf("[wifi] Windows gets %s", yes ? "a Wi-Fi adapter" : "no Wi-Fi adapter: its services for one are not on this drive or disabled");
}

bool wifi_line(const char* text) {
    if (std::strcmp(text, "back") == 0) {
        air().panel_back.fetch_add(1, std::memory_order_acq_rel);
        PN_INFO("[wifi] user returned from Android Wi-Fi panel");
        return true;
    }
    Air next;
    int on = 0, used = 0;
    if (std::sscanf(text, "%d%n", &on, &used) != 1) return false;
    next.on = on;
    int here, security, dbm, mhz, start, end;
    while (next.count < kMost) {
        text += used, used = start = end = 0;
        if (std::sscanf(text, "%d %d %d %d %n%*s%n", &here, &security, &dbm, &mhz, &start, &end) != 4 || end <= start || (end - start) % 2 || end - start > 64) break;
        Network& n = next.all[next.count++];
        n.here = here, n.security = static_cast<u8>(std::clamp<int>(security, kOpen, kEnterprise)), n.dbm = dbm;
        if (mhz >= 2400 && mhz <= 7200) n.mhz = static_cast<u32>(mhz);  // Android says -1 when it does not know
        n.length = static_cast<u8>((end - start) / 2);
        for (int i = 0; i < n.length; ++i) {
            const char two[3] = {text[start + 2 * i], text[start + 2 * i + 1], 0};
            n.ssid[i] = static_cast<u8>(std::strtoul(two, nullptr, 16));
        }
        used = end;
    }
    bool net_switched = false;
    {
        win32k::UserGuard g;
        Air& a = air();
        std::string prev_here, next_here;
        for (u32 i = 0; i < a.count; ++i) if (a.all[i].here) prev_here = a.all[i].name();
        for (u32 i = 0; i < next.count; ++i) if (next.all[i].here) next_here = next.all[i].name();
        net_switched = (a.on != next.on) || (prev_here != next_here);
        a.told = true, a.on = next.on, a.count = next.count;
        std::copy(next.all, next.all + next.count, a.all);
        ++a.news;
    }
    if (net_switched) reset_panel_budget();
    PN_INFO("[phone] Wi-Fi is %s, with %u networks", on ? "on" : "off", next.count);
    return true;
}

// What pntwifi.dll reads (driver/wifi): the network that Android uses, once it is another than the last one that it got.
struct Present {
    u32 security = 0, length = 0;  // without a network 0
    u8 ssid[32] = {};
    bool operator==(const Present&) const = default;
};
struct Watcher : Opened {
    std::optional<Present> last;
    u32 last_bump = 0;
};

std::shared_ptr<File> wifi_open(const std::u16string& device) {
    if (device.compare(0, 11, u"NATIVEWIFIP") != 0 || !has_wifi_adapter()) return nullptr;
    // For WlanSvc and pntwifi.dll. Programs ask WlanSvc; here they would get the network's name, and could end the connection.
    if (!devices::may_change_devices("the Wi-Fi adapter")) return nullptr;
    const bool for_us = device == u"NATIVEWIFIP\\ANDROID";
    if (device.size() > 12 && !for_us) {
        const std::vector<Interface> all = interfaces();
        if (std::none_of(all.begin(), all.end(), [&](const Interface& i) { return i.type == 71 && device.substr(12) == i.guid; })) return nullptr;
    }
    auto f = make_fd_file(-1, false, Device::Wifi);
    if (for_us) {
        auto w = std::make_shared<Watcher>();
        w->what = Opened::Android;
        f->state = w;
        retry_with_network();
        logf("[wifi] pntwifi opened NATIVEWIFIP\\ANDROID");
    } else if (device.size() > 12) {
        auto r = std::make_shared<Radio>();
        r->what = Opened::Adapter;
        r->seen = news();
        r->android_on = around().on;
        for (bool& on : r->on) on = r->android_on;
        f->state = r;
        retry_with_network();
        logf("[wifi] WlanSvc opened adapter %s", narrow(device.substr(12)).c_str());
    }
    attach_endpoint(*f, -1);
    return f;
}

NTSTATUS wifi_read(Call& c, const std::shared_ptr<File>& f, u64 buf, u32 len) {
    if (!f->state) return st::INVALID_DEVICE_REQUEST;
    if (is(*f, Opened::Android)) return submit_io(c, f, 0, [w = std::weak_ptr<File>(f), buf, len](NTSTATUS& s, u64& info, NTSTATUS end) {
        auto file = w.lock();
        if (end || !file) return s = end ? end : 0xC0000120, true;
        Present p;
        const Around a = around();
        if (const Network* n = a.here()) {
            p.security = n->security == kOpen ? kOpen : kPassword, p.length = n->length;
            std::memcpy(p.ssid, n->ssid, n->length);
        }
        auto& watcher = *std::static_pointer_cast<Watcher>(file->state);
        const u32 bump = air().watcher_bump.load(std::memory_order_acquire);
        if (watcher.last == p && watcher.last_bump == bump) return false;
        watcher.last = p;
        watcher.last_bump = bump;
        s = answer({reinterpret_cast<const char*>(&p), sizeof p}, buf, len, info);
        return true;
    });
    return submit_io(c, f, 0, [w = std::weak_ptr<File>(f), buf, len](NTSTATUS& s, u64& info, NTSTATUS end) {
        auto file = w.lock();
        if (end || !file) return s = end ? end : 0xC0000120, true;
        Radio& r = radio(*file);
        std::lock_guard lk(r.mu);
        r.look();
        if (r.messages.empty()) return false;
        const std::string& m = r.messages.front();
        PN_INFO("[wifi] message %u, %zu bytes, room for %u", *reinterpret_cast<const u32*>(m.data()), m.size(), len);
        s = answer(len < m.size() ? m.substr(0, 8) : m, buf, len, info);  // {what, bytes}: it is read again with more room
        if (len < m.size()) s = st::BUFFER_OVERFLOW;
        else {
            r.messages.pop_front();
            if (r.messages.empty() && air().join_state.load(std::memory_order_acquire) == kJoinAssociating) {
                const u32 epoch = air().join_epoch.load(std::memory_order_acquire);
                std::thread([epoch] {
                    ::usleep(250'000);
                    u32 expected = kJoinAssociating;
                    if (air().join_epoch.load(std::memory_order_acquire) == epoch &&
                        air().join_state.compare_exchange_strong(expected, kJoinConnected, std::memory_order_acq_rel)) {
                        logf("[wifi] Wi-Fi adapter connected (Wcmsvc notified after 250ms settle)");
                        notify_network_change();
                    }
                }).detach();
            }
        }
        return true;
    });
}

NTSTATUS wifi_ioctl(Call& c, const std::shared_ptr<File>& f, u32 code, u64 in, u32 in_len, u64 out, u32 out_len) {
    const auto done = [&](NTSTATUS s, u64 info) {
        if (s < 0xC0000000) complete_io(c, c.arg(1), c.arg(4), s, info);
        return s;
    };
    if (!is(*f, Opened::Adapter)) {
        PN_REFUSED("[wifi] request %x (%u, %u bytes) without an adapter", code, in_len, out_len);
        return st::INVALID_DEVICE_REQUEST;
    }
    Radio& r = radio(*f);
    const bool set = in_len >= 4 && *gp<u32>(in) == 1;
    if (!set) {
        Bytes b;
        std::unique_lock lk(r.mu);
        u64 info = 0;
        if (query(r, code, out_len, b)) {
            PN_INFO("[wifi] %x asked: %zu bytes of %u", code, b.size(), out_len);
            const NTSTATUS s = answer(b, out, out_len, info);
            return done(s, info);
        }
        PN_REFUSED("[wifi] request %x (%u, %u bytes) is not known", code, in_len, out_len);
        return st::INVALID_DEVICE_REQUEST;
    }
    const u32 value = in_len >= 8 ? gp<u32>(in)[1] : 0;
    // Only of these it is said what is set: others bring keys.
    const bool plain = code == 0x12C010 || code == 0x12C334 || code == 0x12C1D4;
    if (plain) PN_INFO("[wifi] %x set to %x", code, value);
    else PN_INFO("[wifi] %x set, %u bytes", code, in_len);
    std::unique_lock lk(r.mu);
    switch (code) {
        case 0x12C010: r.mode = in_len >= 12 ? gp<u32>(in)[2] : value; break;
        case 0x12C334: r.phy = std::min<u32>(value, std::size(kPhys) - 1); break;
        case 0x12C1D4: {
            const bool want_on = value != 0;
            r.turn(r.phy, want_on);
            bool any_phy_on = false;
            for (bool p_on : r.on) any_phy_on |= p_on;
            const bool prev = air().user_wifi_on.exchange(any_phy_on, std::memory_order_acq_rel);
            if (prev != any_phy_on) logf("[wifi] radio power state -> %s (phy %u = %d)", any_phy_on ? "on" : "off", r.phy, want_on);
            if (!any_phy_on) {
                if (!r.joined.empty()) {
                    r.left(kByWindows);
                    r.left(kOver);
                }
                air().join_epoch.fetch_add(1, std::memory_order_acq_rel);
                air().join_state.store(kJoinIdle, std::memory_order_release);
                if (prev) notify_network_change();
            } else {
                air().watcher_bump.fetch_add(1, std::memory_order_acq_rel);
                ++air().news;
                if (!prev) notify_network_change();
                if (!around().on && settings_in_front()) ask_wifi_panel();
            }
            tell_soon();
            break;
        }
        case 0x12C118: r.wanted.assign(gp<char>(in) + 8, std::min<u32>(value, 32)); break;  // DOT11_SSID
        case 0x128018: {  // scan: the answer is there when it is over
            lk.unlock();
            const bool looks = settings_in_front();
            PN_INFO("[wifi] a scan%s", looks ? ", as somebody looks at the networks" : "");
            if (looks) win32k::tell_display("W look");
            std::memset(gp<void>(out), 0, out_len);
            return submit_io(c, f, 0, [out_len](NTSTATUS& s, u64& info, NTSTATUS end) { return s = end, info = out_len, true; });
        }
        case 0x128020:  // reset: from here on nothing is joined
            r.joined.clear();
            air().join_epoch.fetch_add(1, std::memory_order_acq_rel);
            if (air().join_state.exchange(kJoinIdle, std::memory_order_acq_rel) != kJoinIdle) notify_network_change();
            break;
        case 0x1280F8: {
            const Around a = around();
            const Network* n = a.here();
            if (n && n->name() == r.wanted && air().user_wifi_on.load(std::memory_order_acquire)) {
                logf("[wifi] associating with Android Wi-Fi (security=%u, %u MHz, %d dBm)", n->security, n->mhz, n->dbm);
                r.association(*n);
                notify_network_change();
                tell_soon();
            } else if (settings_in_front() && ask_wifi_panel()) {
                // User chose another network in Windows Wi-Fi settings: open Android's Wi-Fi panel and hold this
                // join request pending until Android switches or the user returns (docs/research/10-wifi.md, section 9).
                const std::string target = r.wanted;
                const u32 back_before = air().panel_back.load(std::memory_order_acquire);
                const u64 started_ms = win32k::now_ms();
                auto finished = std::make_shared<std::atomic<bool>>(false);
                lk.unlock();
                const NTSTATUS s = submit_io(
                    c, f, 0,
                    [w = std::weak_ptr<File>(f), out, out_len, target, back_before, started_ms, finished, back_at = u64{0}](
                        NTSTATUS& s, u64& info, NTSTATUS end) mutable {
                        auto file = w.lock();
                        if (end || !file) {
                            finished->store(true, std::memory_order_release);
                            return s = end ? end : 0xC0000120, true;
                        }
                        const Around cur = around();
                        const Network* now_here = cur.here();
                        if (now_here && now_here->name() == target && air().user_wifi_on.load(std::memory_order_acquire)) {
                            Radio& rad = radio(*file);
                            {
                                std::lock_guard g(rad.mu);
                                rad.wanted = target;
                                rad.association(*now_here);
                            }
                            notify_network_change();
                            tell_soon();
                            finished->store(true, std::memory_order_release);
                            std::memset(gp<void>(out), 0, out_len);
                            return info = out_len, s = st::SUCCESS, true;
                        }
                        const u64 now = win32k::now_ms();
                        if (!back_at && air().panel_back.load(std::memory_order_acquire) != back_before) back_at = now;
                        const bool timed_out = (now - started_ms >= 45'000) || (back_at && now - back_at >= 3'000);
                        if (!timed_out) return false;
                        finished->store(true, std::memory_order_release);
                        std::memset(gp<void>(out), 0, out_len);
                        if (out_len >= 4) *gp<u32>(out) = 0xC0000001;
                        return info = out_len, s = st::SUCCESS, true;
                    });
                std::thread([finished] {
                    for (int i = 0; i < 100 && !finished->load(std::memory_order_acquire); ++i) {
                        ::usleep(500'000);
                        retry_io();
                    }
                }).detach();
                return s;
            } else {
                // That it failed is said later. wlanmsm.dll frees the record of a request that fails at once, although
                // the thread pool still has its completion.
                lk.unlock();
                const NTSTATUS s = submit_io(c, f, 0, [out, out_len, now = true](NTSTATUS& s, u64& info, NTSTATUS end) mutable {
                    if (std::exchange(now, false)) return false;
                    if (end) return s = end, true;
                    std::memset(gp<void>(out), 0, out_len);
                    if (out_len >= 4) *gp<u32>(out) = 0xC0000001;
                    return info = out_len, true;
                });
                tell_soon();
                return s;
            }
            break;
        }
        case 0x1280FC:
            if (!r.joined.empty()) r.left(kByWindows);
            r.left(kOver);
            air().join_epoch.fetch_add(1, std::memory_order_acq_rel);
            if (air().join_state.exchange(kJoinIdle, std::memory_order_acq_rel) != kJoinIdle) notify_network_change();
            tell_soon();
            break;
    }
    std::memset(gp<void>(out), 0, out_len);
    return done(st::SUCCESS, out_len);
}

}  // namespace pn
