// The session's sound: a device that Windows' audio service finds, and behind it the memory in which our endpoint plugin
// (driver/speaker, in audiodg.exe) and the one who plays its frames meet (driver/common/sound.hpp).
#include "sound.hpp"

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>

#include "../../driver/common/sound.hpp"
#include "../deaths.hpp"
#include "../fs.hpp"
#include "../log.hpp"
#include "../registry.hpp"
#include "../vm.hpp"
#include "../win32k/host.hpp"
#include "../win32k/session.hpp"
#include "../win32k/window.hpp"
#include "devices.hpp"

namespace pn {
namespace {

using sound::Frame, sound::Shared;

Shared* shared() {
    static Shared* s = [] {
        void* p = mmap(nullptr, sound::kSize, PROT_READ | PROT_WRITE, MAP_SHARED, win32k::kSoundFd, 0);
        return p == MAP_FAILED ? nullptr : static_cast<Shared*>(p);
    }();
    return s;
}

void wake(Shared* s) { syscall(SYS_futex, reinterpret_cast<u32*>(&s->turn), FUTEX_WAKE, 0x7FFFFFFF, nullptr, nullptr, 0); }

// Who played has ended without a word: the reader is not to wait for more.
void silence(const Death& d) {
    Shared* s = shared();
    u32 pid = d.pid;
    if (!s || !pid || !s->running.compare_exchange_strong(pid, 0)) return;
    s->turn.fetch_add(1);
    wake(s);
    win32k::display().ev.notify_all();
    PN_INFO("[sound] process %u played, and has ended", d.pid);
}

// POCKETNT_SOUND=FILE, for tests: what is played goes into that file, 16 bits, stereo, 48000 Hz, and without a head, at
// the pace of a loudspeaker. Here is the reader of the memory that the app is otherwise.
void write_down(const char* path) {
    Shared* s = shared();
    FILE* f = std::fopen(path, "wb");
    if (!s || !f) {
        PN_REFUSED("[sound] nothing can be written to %s", path);
        return;
    }
    auto now = [] {
        timespec t;
        clock_gettime(CLOCK_BOOTTIME, &t);
        return t.tv_sec * 1000000000ull + t.tv_nsec;
    };
    timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    u64 frames = 0, quiet = sound::kRate;  // in the file; without a sound at its end
    for (bool reads = false;;) {
        const u32 turn = s->turn;
        if (!s->running) {
            if (reads) s->reader = 0, reads = false, std::fflush(f);
            syscall(SYS_futex, reinterpret_cast<u32*>(&s->turn), FUTEX_WAIT, turn, nullptr, nullptr, 0);
            clock_gettime(CLOCK_MONOTONIC, &next);
            continue;
        }
        if (!reads || !s->reader) s->read_at = now(), s->reader = 1, reads = true;
        next.tv_nsec += 10'000'000;
        if (next.tv_nsec >= 1'000'000'000) next.tv_nsec -= 1'000'000'000, ++next.tv_sec;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
        const sound::Piece p = sound::piece(s, sound::kRate / 100);
        for (u32 i = 0; i < p.frames;) {
            const u32 at = (p.at + i) % sound::kFrames, n = std::min(p.frames - i, sound::kFrames - at);
            const Frame* from = sound::ring(s) + at;
            std::fwrite(from, sizeof(Frame), n, f);
            for (u32 j = 0; j < n; ++j, ++frames) {
                if (!from[j].left && !from[j].right) {
                    ++quiet;
                    continue;
                }
                // Tests take the way through Windows from this: when the sound reaches the loudspeaker.
                if (std::exchange(quiet, 0) >= sound::kRate / 10) {
                    const u64 t = now() / 1000;
                    PN_INFO("[sound] frame %llu of the file is one with sound, taken out at %llu.%06llu s", (unsigned long long)frames,
                            (unsigned long long)(t / 1000000), (unsigned long long)(t % 1000000));
                }
            }
            i += n;
        }
        if (p.frames < sound::kRate / 100) s->missing.fetch_add(sound::kRate / 100 - p.frames);
        s->read = p.at + p.frames;
        s->read_at = now();
    }
}

// Where Audiosrv keeps the volume of what programs play, as a part of the full amplitude in 32 bits, and writes it with
// each step of a volume key. Ringing and notifications have a value of their own (SystemVolume).
constexpr char16_t kVolumes[] = u"\\REGISTRY\\MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Audio\\VolumeSettings\\Speaker";
constexpr char16_t kVolume[] = u"MediaPlusVolume";

}  // namespace

void value_was_set(const RegNode& key, const std::u16string& name, u32 type, const void* data, size_t size) {
    if (name.size() != std::size(kVolume) - 1 || upcase(name) != upcase(kVolume) || type != reg::REG_DWORD || size != 4 || !shared()) return;
    if (upcase(reg_path(key)) != upcase(kVolumes)) return;
    u32 v;
    std::memcpy(&v, data, 4);
    shared()->full = v == 0xFFFFFFFF;
}

bool volume_is_full() { return shared() && shared()->full; }

void sound_host_init() {
    on_death(silence);
    if (const char* path = std::getenv("POCKETNT_SOUND")) std::thread(write_down, path).detach();
}

bool sound_plays() { return shared() && shared()->running; }

NTSTATUS sound_ioctl(u32 code, u64 out, u32 out_len, u64& info) {
    if (!shared()) return st::NO_MEMORY;
    if (!devices::may_change_devices("the memory for sound")) return st::ACCESS_DENIED;
    if (code == sound::kTurn) {
        wake(shared());
        win32k::display().ev.notify_all();  // the host tells the app
        return st::SUCCESS;
    }
    if (code != sound::kMap) return st::INVALID_DEVICE_REQUEST;
    if (out_len < 8) return st::BUFFER_TOO_SMALL;
    u64 base = 0;
    const NTSTATUS s = AddressSpace::get().map_view(base, sound::kSize, MEM_MAPPED, PAGE_READWRITE, win32k::kSoundFd, 0, true, nullptr);
    if (!nt_success(s)) return s;
    *gp<u64>(out) = base;
    info = 8;
    return st::SUCCESS;
}

// Virtual haptics/vibration device for Windows.Devices.Haptics.dll (SimpleHapticsController & VibrationDevice)
// and ShellChrome.dll (softwarebuttonrouter.cpp, navigation bar touch haptics).
// Verified against W10M 10.0.15254 Windows.Devices.Haptics.dll+0x15560..0x15640 and ShellChrome.dll+0x16e1d0..0x16e1fc:
//   Device interface GUID: {825E8FD3-6467-4A5B-ABFB-BB010734FF4D}
//   IOCTL 0x00228000, 48-byte (0x30) input buffer:
//     +0x00 u32 size (48), +0x04 u32 version (1), +0x08 u32 count (1), +0x0c u32 reserved (0),
//     +0x10 u32 mode (2), +0x14 u32 intensity (0..100), +0x2c u32 duration_or_state:
//       - 0: stop/cancel vibration
//       - 1: start continuous vibration (ShellChrome.dll sends 1, sleeps Duration ms, then sends 0)
//       - >1: one-shot duration in milliseconds (Windows.Devices.Haptics.dll sends 2..5000 ms)
NTSTATUS haptics_ioctl(u32 code, u64 in, u32 in_len, u64& info) {
    info = 0;
    constexpr u32 kIoctlVibrate = 0x00228000;
    if (code != kIoctlVibrate) {
        PN_INFO("[haptics] unknown ioctl 0x%x (in_len=%u)", code, in_len);
        return st::INVALID_DEVICE_REQUEST;
    }
    if (!in || in_len < 0x30 || !AddressSpace::get().readable(in, 0x30)) return st::INVALID_PARAMETER;
    u32 fields[12];
    std::memcpy(fields, gp<void>(in), sizeof fields);
    const u32 mode = fields[4];
    const u32 intensity = std::min<u32>(fields[5], 100);
    const u32 raw_dur = fields[11];
    static std::atomic<u64> last_touch_ms{0};
    auto now_ms = []() -> u64 {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<u64>(ts.tv_sec) * 1000ull + static_cast<u64>(ts.tv_nsec) / 1000000ull;
    };
    const u64 now = now_ms();
    if (raw_dur == 0) {
        // ShellChrome.dll sends raw=1, sleeps Duration (25 ms), then sends raw=0.
        // Turn raw=1 into a self-terminating 35 ms one-shot pulse on Android and skip its immediate follow-up
        // stop so IPC latency cannot cancel the motor before spin-up.
        const u64 prev = last_touch_ms.load(std::memory_order_relaxed);
        if (prev && now >= prev && now - prev < 150) return st::SUCCESS;
        PN_INFO("[haptics] cancel intensity=%u mode=%u", intensity, mode);
        win32k::tell_display("V 0 0");
        return st::SUCCESS;
    }
    u32 duration_ms = 0;
    if (raw_dur == 1) {
        last_touch_ms.store(now, std::memory_order_relaxed);
        duration_ms = 35;
    } else {
        last_touch_ms.store(0, std::memory_order_relaxed);
        duration_ms = std::min<u32>(raw_dur, 5000);
    }
    PN_INFO("[haptics] vibrate raw=%u duration=%u ms intensity=%u mode=%u", raw_dur, duration_ms, intensity, mode);
    win32k::tell_display("V " + std::to_string(duration_ms) + " " + std::to_string(intensity));
    return st::SUCCESS;
}

namespace {

std::shared_ptr<RegNode> ensure_key(const std::u16string& path) {
    std::shared_ptr<RegNode> n;
    bool made = false;
    for (size_t end = path.find(u'\\', std::size(u"\\REGISTRY\\MACHINE\\") - 1);; end = path.find(u'\\', end + 1)) {
        if (!nt_success(reg_create(path.substr(0, end), 0, u"", n, made))) return {};
        if (end == path.npos) return n;
    }
}

void set_reg_dword(const std::shared_ptr<RegNode>& n, const std::u16string& name, u32 v) {
    if (n) reg_set_value(*n, name, reg::REG_DWORD, reinterpret_cast<const u8*>(&v), sizeof v);
}

void haptics_registry() {
    // Enable navigation-bar touch haptics: ShellChrome.dll (softwarebuttonrouter.cpp+0x16dd30..0x16df6c) reads
    // Vibrate, Intensity (0..100, defaults to 0 if missing), and Duration (0..1000 ms, defaults to 1000 if missing).
    if (auto touch_btns = ensure_key(u"\\REGISTRY\\MACHINE\\SYSTEM\\TOUCH\\BUTTONS")) {
        u32 cur_intensity = 0, cur_duration = 0;
        bool has_sup = false, has_vib = false, has_int = false, has_dur = false;
        {
            RegistryLock lk;
            reg_load(*touch_btns);
            has_sup = reg_value(*touch_btns, u"HapticFeedbackSupported") != nullptr;
            has_vib = reg_value(*touch_btns, u"Vibrate") != nullptr;
            if (const RegValue* v = reg_value(*touch_btns, u"Intensity"); v && v->data.size() >= 4) {
                has_int = true;
                std::memcpy(&cur_intensity, v->data.data(), 4);
            }
            if (const RegValue* v = reg_value(*touch_btns, u"Duration"); v && v->data.size() >= 4) {
                has_dur = true;
                std::memcpy(&cur_duration, v->data.data(), 4);
            }
        }
        if (!has_sup) set_reg_dword(touch_btns, u"HapticFeedbackSupported", 1);
        if (!has_vib) set_reg_dword(touch_btns, u"Vibrate", 1);
        if (!has_int || cur_intensity == 0) set_reg_dword(touch_btns, u"Intensity", 80);
        if (!has_dur || cur_duration == 0 || cur_duration > 200) set_reg_dword(touch_btns, u"Duration", 25);
    }
    // Ensure RingerVibrateState is enabled if unset (checked by Windows.Devices.Haptics.dll).
    if (auto ev_sounds = ensure_key(u"\\REGISTRY\\MACHINE\\SOFTWARE\\Microsoft\\EventSounds\\Sounds")) {
        bool has_ringer_vib = false;
        {
            RegistryLock lk;
            reg_load(*ev_sounds);
            has_ringer_vib = reg_value(*ev_sounds, u"RingerVibrateState") != nullptr;
        }
        if (!has_ringer_vib) set_reg_dword(ev_sounds, u"RingerVibrateState", 1);
    }
}

}  // namespace

bool speaker_is_on_the_drive() { return access(path_on_c(u"\\Windows\\System32\\" + std::u16string(speaker::kFile)).c_str(), F_OK) == 0; }

// What a computer has that brings its own endpoint: a device with an interface of the class
// DEVINTERFACE_AUDIOENDPOINTPLUGIN, and in its properties the class of the plugin, the direction, and the format it
// starts with. Windows makes the endpoint "Speakers" from that. There is no such device for recording.
//
// Not before the image's apps are installed: the audio service and its processes come only when there is a device, and
// the first start has the most processes as it is.
void sound_init() {
    using namespace devices;
    if (!speaker_is_on_the_drive()) return;
    if (!apps_are_installed()) {
        PN_INFO("[sound] no sound in this start: the image's apps are still to be installed");
        return;
    }
    constexpr Guid kPluginInterface = guid("9f2f7b66-65ac-4fa6-8ae4-123c78b89313");
    constexpr Guid kPluginSet = guid("12d83bd7-cf12-46be-8540-812710d3021c");
    constexpr Key kFactory = {kPluginSet, 1}, kDirection = {kPluginSet, 2};
    constexpr Key kFormat = {guid("f19f064d-082c-4e27-bc73-6882a1bb8e4c"), 0};
    constexpr Key kFriendlyName = {guid("a45c254e-df1c-4efd-8020-67d146a850e0"), 14};
    constexpr u32 kTypeBinary = 0x1003;
    constexpr Guid kPlugin = guid("5b6c2f5e-2c1b-4e0b-9c5a-7b1d9e1f4a10");
    struct [[gnu::packed]] {  // WAVEFORMATEXTENSIBLE
        u16 tag = 0xFFFE, channels = 2;
        u32 rate = sound::kRate, bytes_per_second = sound::kRate * 4;
        u16 block = 4, bits = 16, more = 22, valid_bits = 16;
        u32 speakers = 3;
        u8 kind[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};  // PCM
    } format;
    static_assert(sizeof format == 40);
    const u8* bytes = reinterpret_cast<const u8*>(&format);
    const std::u16string name = u"Phone";
    std::vector<u8> chars(name.size() * 2 + 2);
    std::memcpy(chars.data(), name.data(), name.size() * 2);
    announce(u"ROOT\\PNTSPEAKER\\0000", {}, kPluginInterface, u"",
                   {{kFriendlyName, kTypeString, chars}, {kFactory, kTypeGuid, {kPlugin.b, kPlugin.b + 16}}, {kDirection, kTypeUint32, {0, 0, 0, 0}},
                    {kFormat, kTypeBinary, {bytes, bytes + sizeof format}}}, true);

    // Re-announce persisted Render SWD\MMDEVAPI endpoints from the registry. AudioEndpointBuilder only calls
    // SwDeviceCreate on first-ever creation, while MMDevices\Audio\Render\* persists across reboots; without this,
    // PhoneAudioSes / MMDevAPI / XAudio2 fail with ERROR_NOT_FOUND (0x80070490) on subsequent sessions.
    // announce() leaves owner == 0, so if AudioEndpointBuilder later calls SwDeviceCreate for the same id,
    // devices::create() and register_interface() adopt and update the existing objects without collision.
    // GUIDs/PIDs below are standard Windows SDK (mmdeviceapi.h / devpkey.h) keys, verified in AudioEndpointBuilder.dll.
    constexpr Guid kAudioRenderInterface = guid("e6327cad-dcec-4949-ae8a-991e976a79d2");  // DEVINTERFACE_AUDIO_RENDER
    constexpr Key kDeviceDesc = {guid("a45c254e-df1c-4efd-8020-67d146a850e0"), 2};        // DEVPKEY_Device_DeviceDesc
    constexpr Key kIfFriendlyName = {guid("026e516e-b814-414b-83cd-856d6fef4822"), 2};    // DEVPKEY_DeviceInterface_FriendlyName
    constexpr Key kEndpointId = {guid("9c119480-ddc2-4954-a150-5bd240d454ad"), 0};        // PKEY_AudioEndpoint_Id
    constexpr Key kFormFactor = {guid("1da5d803-d492-4edd-8c23-e0c0ffee7f0e"), 0};        // PKEY_AudioEndpoint_FormFactor
    constexpr Key kIconPath = {guid("259abffc-50a7-47ce-af08-68c9a7d73366"), 12};         // PKEY_DeviceClass_IconPath
    constexpr Key kInLocalMachine = {guid("78c34fc8-104a-4aca-9ea4-524d52996e57"), 90};   // PKEY_Devices_InLocalMachineContainer
    constexpr Key kGenericDriverInstalled = {guid("a8b865dd-2e3d-4094-ad97-e593a70c75d6"), 17};  // DEVPKEY_Device_GenericDriverInstalled
    auto str_bytes = [](const std::u16string& s) {
        std::vector<u8> v(s.size() * 2 + 2, 0);
        std::memcpy(v.data(), s.data(), s.size() * 2);
        return v;
    };
    auto read_reg_str = [](const RegValue* v) -> std::u16string {
        if (!v || v->data.size() < 2) return {};
        std::u16string s(v->data.size() / 2, 0);
        std::memcpy(s.data(), v->data.data(), s.size() * 2);
        while (!s.empty() && s.back() == 0) s.pop_back();
        return s;
    };
    const std::vector<u8> dev_true = {0xFF};
    struct SavedRender {
        std::u16string dev_id, ep_id, desc, adapter, icon;
        u32 form_factor = 1;
    };
    std::vector<SavedRender> saved_renders;
    {
        RegistryLock lk;
        std::shared_ptr<RegNode> render;
        if (nt_success(reg_open(u"\\REGISTRY\\MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render", false, render))) {
            reg_load(*render);
            for (const auto& k : render->kids) {
                if (k->deleted) continue;
                reg_load(*k);
                if (const RegValue* ds = reg_value(*k, u"DeviceState"); ds && ds->type == reg::REG_DWORD && ds->data.size() >= 4) {
                    u32 state = 0;
                    std::memcpy(&state, ds->data.data(), 4);
                    if (state == 2) continue;  // skip explicitly disabled (DEVICE_STATE_DISABLED) endpoints
                }
                RegNode* props = reg_child(*k, u"Properties");
                if (!props) continue;
                reg_load(*props);
                const std::u16string dev_id = read_reg_str(reg_value(*props, u"{9c119480-ddc2-4954-a150-5bd240d454ad},2"));
                if (dev_id.empty() || upcase(dev_id).find(u"SWD\\MMDEVAPI\\") != 0) continue;
                SavedRender r;
                r.dev_id = dev_id;
                r.ep_id = dev_id.substr(std::size(u"SWD\\MMDEVAPI\\") - 1);
                r.desc = read_reg_str(reg_value(*props, u"{a45c254e-df1c-4efd-8020-67d146a850e0},2"));
                if (r.desc.empty()) r.desc = u"Speakers";
                r.adapter = read_reg_str(reg_value(*props, u"{b3f8fa53-0004-438e-9003-51a46e139bfc},6"));
                if (r.adapter.empty()) r.adapter = name;
                r.icon = read_reg_str(reg_value(*props, u"{259abffc-50a7-47ce-af08-68c9a7d73366},12"));
                if (r.icon.empty()) r.icon = u"%windir%\\system32\\mmres.dll,-3010";
                if (const RegValue* ff = reg_value(*props, u"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},0"); ff && ff->data.size() >= 4)
                    std::memcpy(&r.form_factor, ff->data.data(), 4);
                saved_renders.push_back(std::move(r));
            }
        }
    }
    for (const SavedRender& r : saved_renders) {
        const std::vector<u8> r_name = str_bytes(r.desc + u" (" + r.adapter + u")");
        const std::vector<u8> r_desc = str_bytes(r.desc);
        const std::vector<u8> r_ep = str_bytes(r.ep_id);
        const std::vector<u8> r_icon = str_bytes(r.icon);
        std::vector<u8> r_ff(4);
        std::memcpy(r_ff.data(), &r.form_factor, 4);
        announce(r.dev_id,
                 {{kFriendlyName, kTypeString, r_name}, {kDeviceDesc, kTypeString, r_desc},
                  {kIconPath, kTypeString, r_icon}, {kInLocalMachine, kTypeBoolean, dev_true},
                  {kGenericDriverInstalled, kTypeBoolean, dev_true}, {kFormFactor, kTypeUint32, r_ff},
                  {kEndpointId, kTypeString, r_ep}},
                 kAudioRenderInterface, u"",
                 {{kFriendlyName, kTypeString, r_name}, {kIfFriendlyName, kTypeString, r_name},
                  {kDeviceDesc, kTypeString, r_desc}, {kIconPath, kTypeString, r_icon},
                  {kInLocalMachine, kTypeBoolean, dev_true}, {kGenericDriverInstalled, kTypeBoolean, dev_true},
                  {kFormFactor, kTypeUint32, r_ff}, {kEndpointId, kTypeString, r_ep}},
                 false);
    }
    // Virtual phone vibration motor for Windows.Devices.Haptics.dll (SimpleHapticsController & VibrationDevice)
    // and ShellChrome.dll (navigation-bar touch haptics).
    haptics_registry();
    constexpr Guid kHapticsInterface = guid("825e8fd3-6467-4a5b-abfb-bb010734ff4d");
    const std::vector<u8> vib_name = str_bytes(u"Vibration");
    announce(u"ROOT\\PNTVIB\\0000",
             {{kFriendlyName, kTypeString, vib_name}, {kInLocalMachine, kTypeBoolean, dev_true}},
             kHapticsInterface, u"",
             {{kFriendlyName, kTypeString, vib_name}, {kIfFriendlyName, kTypeString, vib_name},
              {kInLocalMachine, kTypeBoolean, dev_true}},
             false);
    {
        RegistryLock lk;
        std::shared_ptr<RegNode> key;  // not there before the volume was changed for the first time
        if (nt_success(reg_open(kVolumes, false, key))) {
            reg_load(*key);
            for (const RegValue& v : key->values) value_was_set(*key, v.name, v.type, v.data.data(), v.data.size());
        }
    }
    PN_INFO("[sound] there is a sound device");
}

}  // namespace pn
