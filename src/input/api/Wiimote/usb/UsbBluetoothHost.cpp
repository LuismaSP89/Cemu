#include "input/api/Wiimote/usb/UsbBluetoothHost.h"
#include "input/api/Wiimote/usb/UsbBluetoothProtocol.h"
#include "input/api/Wiimote/usb/UsbBluetoothTrace.h"
#include "input/api/Wiimote/usb/UsbBluetoothBonds.h"
#include "input/api/Wiimote/usb/UsbBluetoothPcm.h"
#include "input/api/Wiimote/usb/UsbBluetoothAdapter.h"
#include "input/api/Wiimote/WiimoteOutputWait.h"
#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "util/helpers/helpers.h"

#ifdef _WIN32
// struct timeval for libusb_handle_events_timeout; the PCH builds Windows.h with WIN32_LEAN_AND_MEAN, which drops winsock
#include <winsock2.h>
#endif
#include <libusb.h>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace {
using namespace UsbBluetooth;
std::uint64_t Milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::uint64_t Microseconds() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::filesystem::path TracePath() {
#ifdef _WIN32
    const auto* path = _wgetenv(L"CEMU_USB_BLUETOOTH_TRACE");
#else
    const auto* path = std::getenv("CEMU_USB_BLUETOOTH_TRACE");
#endif
    return path ? std::filesystem::path(path) : std::filesystem::path{};
}
struct Shared {
    std::mutex mutex;
    Session session;
    bool online = false;
    SpeakerOptions speaker = [] {
        const auto env = [](const char* name) { const auto* value = std::getenv(name); return value ? std::string_view(value) : std::string_view{}; };
        return ResolveSpeakerOptions(env("CEMU_USB_SPEAKER_PCM"), env("CEMU_USB_PCM_RATE"), env("CEMU_USB_SPEAKER_GAIN"));
    }();
    bool pcm = speaker.pcm;
    unsigned speakerGain = speaker.gain, pcmRate = speaker.rate;
    std::string adapterId;
    std::map<Address,PcmSpeaker> speakers;
    std::string status = "Dedicated USB Bluetooth disabled";
    std::string link; // report rate and link mode of the connected remotes, shown under the status
};

class UsbRemote final : public WiimoteDevice {
public:
    UsbRemote(std::shared_ptr<Shared> state, Address address, size_t slot) : m_state(state), m_address(address), m_slot(slot) {}
    std::optional<size_t> preferred_slot() const override { return m_slot; }
    bool write_data(const std::vector<uint8>& b) override {
        auto state = m_state.lock(); if (!state) return false;
        std::scoped_lock lock(state->mutex);
        if(!state->online) return false;
        if(!state->pcm) return state->session.WriteReport(m_address,b);
        auto next=state->speakers[m_address];
        next.SetGain(state->speakerGain);
        next.SetRateLimit(state->pcmRate);
        const auto reports=next.Translate(b,Microseconds());
        if(!next.Accepted() || (!reports.empty() && !state->session.WriteReports(m_address,reports))) return false;
        state->speakers[m_address]=std::move(next);return true;
    }
    std::optional<std::vector<uint8>> read_data() override {
        auto state = m_state.lock(); if (!state) return {};
        std::scoped_lock lock(state->mutex);
        return state->online ? state->session.ReadReport(m_address) : std::nullopt;
    }
    bool operator==(const WiimoteDevice& other) const override {
        const auto* device = dynamic_cast<const UsbRemote*>(&other);
        return device && device->m_state.lock() == m_state.lock() && device->m_address == m_address;
    }
private:
    std::weak_ptr<Shared> m_state;
    Address m_address;
    size_t m_slot;
};

struct Connection {
    struct Slot {
        Connection* owner{};
        libusb_transfer* transfer{};
        std::array<unsigned char, 4096> buffer{};
        unsigned kind{};
        bool active = false;
        bool speaker = false;
        std::uint64_t submittedUs{},dueUs{};
    };
    std::shared_ptr<Shared> state;
    SessionTrace& trace;
    libusb_context* context{};
    libusb_device_handle* handle{};
    unsigned char eventIn{}, aclIn{}, aclOut{};
    std::array<Slot, 4> slots{};
    Bytes eventBytes, aclBytes;
    bool running = false, failed = false, claimed = false, identityLogged = false;
    bool wasReady = false; // the adapter finished initialising at least once on this connection
    std::string failure;   // what broke the transport first, for the log
    bool bondsLoaded=false,bondsWritable=false;
    unsigned bondRevision=0;
    OutputTiming timing;
    WiimoteOutputWait outputWait;
    std::uint64_t nextTiming=0;
    std::uint64_t nextLinkLog=0;
    unsigned linkRevision=0;
    const std::filesystem::path legacyBondPath=ActiveSettings::GetConfigPath("controllerProfiles/usb-bluetooth-bonds.bin");
    std::filesystem::path bondPath;

    explicit Connection(std::shared_ptr<Shared> shared, SessionTrace& sessionTrace) : state(std::move(shared)), trace(sessionTrace) {}
    void Fail(std::string reason) {
        if (!failed) failure = std::move(reason);
        failed = true;
    }
    static const char* KindName(unsigned kind) {
        static constexpr std::array<const char*, 4> names{"HCI event input", "ACL input", "HCI command", "ACL output"};
        return kind < names.size() ? names[kind] : "transfer";
    }
    static const char* StatusName(libusb_transfer_status status) {
        switch (status) {
        case LIBUSB_TRANSFER_ERROR: return "I/O error";
        case LIBUSB_TRANSFER_TIMED_OUT: return "timed out";
        case LIBUSB_TRANSFER_STALL: return "stalled";
        case LIBUSB_TRANSFER_NO_DEVICE: return "adapter unplugged";
        case LIBUSB_TRANSFER_OVERFLOW: return "overflow";
        default: return "failed";
        }
    }
    void Status(std::string text) {
        {
            std::scoped_lock lock(state->mutex);
            if (state->status == text) return;
            state->status = text;
        }
        trace.Line("status: " + text);
        cemuLog_log(LogType::Force, "USB Bluetooth: {}", text);
    }
    bool Open() {
        std::string selection;
        { std::scoped_lock lock(state->mutex); selection = state->adapterId; }
        const auto adapter = ParseAdapterId(selection);
        if (!adapter) { Status("Invalid dedicated Bluetooth USB ID; use four hexadecimal digits:four hexadecimal digits"); return false; }
        if (libusb_init(&context) != LIBUSB_SUCCESS) { Status("USB Bluetooth initialization failed"); return false; }
        libusb_device** list{};
        const auto count = libusb_get_device_list(context, &list);
        if (count < 0) { Status("USB Bluetooth device enumeration failed"); return false; }
        libusb_device* selected = nullptr;
        unsigned matches = 0;
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            libusb_device_descriptor d{};
            if (libusb_get_device_descriptor(list[i], &d) == 0 && AdapterId{d.idVendor, d.idProduct} == *adapter) {
                selected = list[i]; ++matches;
            }
        }
        if (matches != 1) {
            libusb_free_device_list(list, 1);
            Status(matches ? "Multiple selected USB adapters found; refusing ambiguous selection" : "Selected USB adapter " + selection + " is not accessible; verify its connection and WinUSB driver. No other adapter will be used.");
            return false;
        }
        libusb_config_descriptor* config{};
        const int result = libusb_get_active_config_descriptor(selected, &config);
        if (result != 0) {
            libusb_free_device_list(list, 1); Status("Selected adapter has no active USB configuration; verify its driver"); return false;
        }
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(selected, &descriptor) != 0) { libusb_free_config_descriptor(config); libusb_free_device_list(list, 1); Status("Cannot read selected adapter descriptor"); return false; }
        const bool deviceHci = ClassicHciClass(descriptor.bDeviceClass, descriptor.bDeviceSubClass, descriptor.bDeviceProtocol);
        for (unsigned i = 0; i < config->bNumInterfaces; ++i) {
            for (int a = 0; a < config->interface[i].num_altsetting; ++a) {
                const auto& iface = config->interface[i].altsetting[a];
                std::vector<UsbEndpoint> endpoints;
                for (unsigned e = 0; e < iface.bNumEndpoints; ++e) {
                    const auto& ep = iface.endpoint[e];
                    endpoints.push_back({ep.bEndpointAddress, ep.bmAttributes});
                }
                if (const auto selectedEndpoints = StandardHciEndpoints(deviceHci, iface.bInterfaceClass, iface.bInterfaceSubClass,
                    iface.bInterfaceProtocol, iface.bInterfaceNumber, iface.bAlternateSetting, endpoints)) {
                    eventIn = selectedEndpoints->eventIn; aclIn = selectedEndpoints->aclIn; aclOut = selectedEndpoints->aclOut;
                }
            }
        }
        libusb_free_config_descriptor(config);
        if (!eventIn || !aclIn || !aclOut) { libusb_free_device_list(list, 1); Status("Selected adapter is not a supported standard Classic Bluetooth USB HCI interface"); return false; }
        const int opened = libusb_open(selected, &handle);
        libusb_free_device_list(list, 1);
        if (opened != 0) { Status("Cannot open selected adapter " + selection + " with WinUSB; no other adapter will be used"); return false; }
        // Never detach a Windows driver or select a different USB device as a fallback.
        if (libusb_claim_interface(handle, 0) != 0) { Status("Selected interface is unavailable or already owned; close other software using that dongle"); return false; }
        claimed = true;
        for (unsigned i = 0; i < slots.size(); ++i) {
            auto& slot = slots[i]; slot.owner = this; slot.kind = i; slot.transfer = libusb_alloc_transfer(0);
            if (!slot.transfer) { Status("USB Bluetooth transfer allocation failed"); return false; }
        }
        running = true;
        {
            std::scoped_lock lock(state->mutex);
            state->session.Start(Milliseconds()); state->online = true;
            state->speakers.clear();
        }
        libusb_fill_interrupt_transfer(slots[0].transfer, handle, eventIn, slots[0].buffer.data(), 257, Callback, &slots[0], 0);
        libusb_fill_bulk_transfer(slots[1].transfer, handle, aclIn, slots[1].buffer.data(), 4096, Callback, &slots[1], 0);
        Submit(slots[0]); Submit(slots[1]);
        Status("Selected adapter " + selection + " opened exclusively; reading HCI capabilities (no firmware upload)");
        trace.Line(state->pcm?"USB-only PCM8 speaker output enabled; resampled wire rate cap="+std::to_string(state->pcmRate)+"Hz, guest/HID/DolphinBar unchanged":"USB speaker output uses original ADPCM reports");
        if(state->pcm)trace.Line("USB PCM gain="+std::to_string(state->speakerGain)+"; gain2 uses soft limiting; USB-local high-resolution pacing while streaming");
        return !failed;
    }
    static void LIBUSB_CALL Callback(libusb_transfer* t) {
        auto& slot = *static_cast<Slot*>(t->user_data); auto& c = *slot.owner;
        slot.active = false;
        if(slot.kind==3 && slot.speaker && c.running) c.timing.Complete(Microseconds()-slot.submittedUs,t->status==LIBUSB_TRANSFER_COMPLETED);
        if (t->status == LIBUSB_TRANSFER_COMPLETED) {
            if (slot.kind < 2 && c.running) {
                // an empty completion carries no data but the endpoint must keep being read
                if (t->actual_length > 0) c.Feed(slot.kind == 0, std::span(slot.buffer.data(), size_t(t->actual_length)));
                if (!c.failed) c.Submit(slot);
            }
        } else if (t->status != LIBUSB_TRANSFER_CANCELLED && c.running) c.Fail(std::string(KindName(slot.kind)) + " " + StatusName(t->status));
    }
    void Submit(Slot& slot) {
        slot.submittedUs=Microseconds();
        const int submitted = libusb_submit_transfer(slot.transfer);
        if (submitted == 0) {slot.active = true;if(slot.kind==3 && slot.speaker){++timing.submitted;timing.Deadline(slot.submittedUs,slot.dueUs);}}
        else Fail(std::string(KindName(slot.kind)) + " not accepted: " + libusb_error_name(submitted));
    }
    void Feed(bool events, std::span<const std::uint8_t> bytes) {
        auto& pending = events ? eventBytes : aclBytes;
        if (pending.size() + bytes.size() > 8192) { Fail(std::string(events ? "HCI event" : "ACL") + " stream overflow"); return; }
        pending.insert(pending.end(), bytes.begin(), bytes.end());
        const size_t header = events ? 2 : 4;
        size_t used = 0;
        std::scoped_lock lock(state->mutex);
        while (pending.size() - used >= header) {
            const auto view = std::span(pending).subspan(used);
            const size_t n = header + (events ? view[1] : Read16(view, 2));
            if (n > (events ? 257u : 2048u)) { Fail(std::string("oversized ") + (events ? "HCI event" : "ACL packet")); break; }
            if (view.size() < n) break;
            if (events) {
                trace.Event(view.first(n));
                state->session.Event(view.first(n));
                if(!bondsLoaded && n>=12 && view[0]==0x0e && Read16(view,3)==0x1009 && view[5]==0) {
                    bondsLoaded=true;
                    bondPath=AdapterBondPath(legacyBondPath,state->session.LocalAddress());
                    const auto bonds=LoadAdapterBonds(legacyBondPath,state->session.LocalAddress());
                    bondsWritable=bonds && state->session.RestoreBonds(*bonds);
                    trace.Line(bondsWritable?"Stored USB bond cache loaded; remotes="+std::to_string(bonds->size()):"USB bond cache unreadable or mismatched; using session pairing only, file preserved");
                }
                if (!identityLogged && n >= 14 && view[0] == 0x0e && Read16(view, 3) == 0x1001 && view[5] == 0) {
                    identityLogged = true;
                    cemuLog_log(LogType::Force, "USB Bluetooth capabilities: HCI={} manufacturer={} LMP_subversion=0x{:04x}; no firmware upload",
                        state->session.HciVersion(), state->session.Manufacturer(), state->session.Subversion());
                }
            } else {
                if(trace.Enabled() && n>=12 && ((Read16(view,0)>>12)&3)!=1 && Read16(view,6)==1) {
                    trace.Line("L2CAP signaling RX code="+std::to_string(view[8])+" length="+std::to_string(Read16(view,10))+
                        ((view[8]==3 && n>=20)?" result="+std::to_string(Read16(view,16)):""));
                }
                if (trace.Enabled() && n >= 9 && ((Read16(view, 0) >> 12) & 3) != 1) {
                    const auto handle = Read16(view, 0) & 0xfff;
                    for (const auto& remote : state->session.Remotes()) {
                        if (remote.handle == handle && remote.control.local == Read16(view, 6)) trace.HidControl(handle, view[8]);
                    }
                }
                state->session.AclInput(view.first(n));
            }
            used += n;
        }
        pending.erase(pending.begin(), pending.begin() + used);
    }
    bool Step() {
        std::optional<Bytes> command, acl;
        std::optional<std::vector<Bond>> newBonds;
        Address host{};
        bool timedAudio=false;
        std::uint64_t aclDueUs{};
        std::string status,timingLine,discoveryLine,linkLog;
        std::vector<std::string> notes;
        {
            std::scoped_lock lock(state->mutex);
            state->session.Tick(Milliseconds());
            if (linkRevision != state->session.LinkRevision()) {
                linkRevision = state->session.LinkRevision();
                state->link = state->session.LinkSummary();
            }
            notes = state->session.TakeNotes();
            if (Milliseconds() >= nextLinkLog) {
                nextLinkLog = Milliseconds() + 30000;
                linkLog = state->session.TakeLinkLog();
            }
            if(state->online && state->pcm && state->session.Ready()) {
                for(auto& [address,speaker]:state->speakers) if(speaker.Buffered()) {
                    auto next=speaker;
                    auto reports=next.Flush(Microseconds());
                    if(!reports.empty() && state->session.WriteReports(address,reports)) speaker=std::move(next);
                }
            }
            if(trace.Enabled()) {
                timing.ObserveQueue(state->session.QueuedAcl(),state->session.QueuedAcl() && state->session.InflightAcl()>=state->session.AclLimit());
                if(Milliseconds()>=nextTiming) {
                    nextTiming=Milliseconds()+5000;
                    timingLine=timing.Summary(state->session.AudioQueued(),state->session.AudioRejected(),state->session.InflightAcl(),state->session.AclLimit());
                    discoveryLine=state->session.DiscoverySummary();
                }
            }
            status = state->session.Status();
            wasReady |= state->session.Ready();
            if (!state->session.Error().empty()) { status = state->session.Error(); failed = true; }
            if (!failed && !slots[2].active) command = state->session.TakeCommand();
            if (!failed && !slots[3].active) {acl = state->session.TakeAcl(Microseconds());aclDueUs=state->session.LastAclDueUs();}
            timedAudio=state->pcm && state->session.AudioActive();
            if(bondsWritable && bondRevision!=state->session.BondRevision()) {
                bondRevision=state->session.BondRevision();host=state->session.LocalAddress();
                auto bonds=state->session.Bonds();if(!bonds.empty()) newBonds=std::move(bonds);
            }
        }
        if(!timingLine.empty()) trace.Line(timingLine);
        for (const auto& note : notes) { trace.Line("link: " + note); cemuLog_log(LogType::Force, "USB Bluetooth link: {}", note); }
        if (!linkLog.empty()) { trace.Line("link: " + linkLog); cemuLog_log(LogType::Force, "USB Bluetooth link, last 30 s: {}", linkLog); }
        if(!discoveryLine.empty()) trace.Line(discoveryLine);
        if(newBonds) trace.Line(SaveBonds(bondPath,host,*newBonds)?"Authenticated USB bonds saved with Windows user encryption; remotes="+std::to_string(newBonds->size()):"USB bond save failed; current session remains usable");
        Status(std::move(status));
        if (failed) return false;
        if (command) {
            trace.Command(*command);
            auto& slot = slots[2];
            libusb_fill_control_setup(slot.buffer.data(), 0x20, 0, 0, 0, static_cast<std::uint16_t>(command->size()));
            std::copy(command->begin(), command->end(), slot.buffer.begin() + LIBUSB_CONTROL_SETUP_SIZE);
            libusb_fill_control_transfer(slot.transfer, handle, slot.buffer.data(), Callback, &slot, 1000);
            Submit(slot);
        }
        if (acl) {
            auto& slot = slots[3]; std::copy(acl->begin(), acl->end(), slot.buffer.begin());
            if(trace.Enabled() && acl->size()>=12 && Read16(*acl,6)==1) trace.Line("L2CAP signaling TX code="+std::to_string((*acl)[8])+" length="+std::to_string(Read16(*acl,10)));
            slot.speaker=acl->size()>=10 && (*acl)[8]==0xa2 && (*acl)[9]==0x18;
            slot.dueUs=aclDueUs;
            libusb_fill_bulk_transfer(slot.transfer, handle, aclOut, slot.buffer.data(), static_cast<int>(acl->size()), Callback, &slot, 1000);
            Submit(slot);
        }
        // Don't use a coarse libusb timeout to clock10ms audio packets.
        timeval wait{0, timedAudio?0:2000};
        const auto result = libusb_handle_events_timeout(context, &wait);
        if (result < 0 && result != LIBUSB_ERROR_INTERRUPTED) Fail(std::string("USB event handling: ") + libusb_error_name(result));
        if(timedAudio && !failed)outputWait.WaitUntil(std::chrono::steady_clock::now()+std::chrono::microseconds(500),true);
        if (failed) {
            std::string error;
            { std::scoped_lock lock(state->mutex); if (state->session.Error().empty()) state->session.TransportFailed(failure); error = state->session.Error(); }
            Status(std::move(error));
        }
        return !failed;
    }
    bool Close() {
        {std::scoped_lock lock(state->mutex);trace.Line(timing.Summary(state->session.AudioQueued(),state->session.AudioRejected(),state->session.InflightAcl(),state->session.AclLimit()));}
        trace.Line("USB transport closing; input marked offline");
        { std::scoped_lock lock(state->mutex); state->online = false; state->link.clear(); }
        if(running && !failed) {
            { std::scoped_lock lock(state->mutex);state->session.BeginShutdown(); }
            const auto deadline=Milliseconds()+750;
            while(Milliseconds()<deadline) {
                bool pending;
                {std::scoped_lock lock(state->mutex);pending=state->session.ShutdownPending();}
                if(!pending || !Step()) break;
            }
            {std::scoped_lock lock(state->mutex);trace.Line(state->session.ShutdownPending()?"USB disconnect grace expired; bounded cancellation follows":"USB remote disconnects completed before adapter release");}
        }
        running = false;
        for (auto& slot : slots) if (slot.active) libusb_cancel_transfer(slot.transfer);
        const auto until = Milliseconds() + 2000;
        const auto active = [&] { return std::any_of(slots.begin(), slots.end(), [](const auto& s) { return s.active; }); };
        while (active() && Milliseconds() < until) {
            timeval wait{0, 10000}; libusb_handle_events_timeout(context, &wait);
        }
        if (active()) return false;
        for (auto& slot : slots) if (slot.transfer) { libusb_free_transfer(slot.transfer); slot.transfer = nullptr; }
        if (claimed) libusb_release_interface(handle, 0);
        if (handle) { libusb_close(handle); handle = nullptr; }
        if (context) { libusb_exit(context); context = nullptr; }
        return true;
    }
};
} // namespace

struct UsbBluetoothHost::Impl {
    std::shared_ptr<Shared> state = std::make_shared<Shared>();
    SessionTrace trace{TracePath()};
    std::atomic_bool enabled = false, stop = false;
    std::atomic_uint64_t wake = 0;
    std::mutex waitMutex;
    std::condition_variable condition;
    std::thread worker;
    std::mutex shutdownMutex;

    Impl() {
        state->adapterId = GetConfig().wiimote_usb_adapter.GetValue();
        worker = std::thread([this] { Run(); });
    }
    ~Impl() { Shutdown(); }
    void Shutdown() { std::scoped_lock lock(shutdownMutex);stop=true;condition.notify_all();if(worker.joinable())worker.join(); }
    // retry = 0 sleeps until the host is enabled or woken up; otherwise the adapter is opened again after that long
    void Wait(std::uint64_t epoch, std::chrono::milliseconds retry) {
        std::unique_lock lock(waitMutex);
        if (retry.count()) condition.wait_for(lock, retry, [&] { return stop || !enabled || wake != epoch; });
        else condition.wait(lock, [&] { return stop || (enabled && wake != epoch); });
    }
    void Run() {
        SetThreadName("USB-Bluetooth");
        unsigned failures = 0; // consecutive attempts that never got the adapter ready
        while (!stop) {
            const auto epoch = wake.load();
            if (!enabled) { failures = 0; Wait(epoch, std::chrono::milliseconds(0)); continue; }
            auto connection = std::make_unique<Connection>(state, trace);
            const bool opened = connection->Open();
            const auto openedAt = Milliseconds();
            if (opened) {
                while (!stop && enabled && connection->Step()) {}
            }
            // Anything other than the user switching the host off: a USB transfer that failed, an HCI
            // command the adapter did not answer, the dongle being re-enumerated by Windows...
            const bool broken = !stop && enabled;
            // a session that worked for a while, as opposed to one that falls over as soon as it starts
            const bool worked = connection->wasReady && Milliseconds() - openedAt >= 10000;
            if (!connection->Close()) {
                connection->Status("USB cancellation did not complete; restart this private Cemu before retrying");
                // Retain outstanding callback storage instead of freeing it while Windows may still reference it.
                connection.release(); enabled = false;
                std::unique_lock lock(waitMutex); condition.wait(lock, [&] { return stop.load(); });
                return;
            }
            if (!enabled) {
                std::scoped_lock lock(state->mutex); state->status = "Dedicated USB Bluetooth disabled";
            }
            if (stop) break;
            if (!broken) { failures = 0; Wait(wake.load(), std::chrono::milliseconds(0)); continue; }
            // Never stay closed after a failure: nothing but the Pair button used to reopen the adapter, so
            // remotes that had been playing could not come back with A or red SYNC. A session that was
            // working is reopened at once (the remotes lose their link and reconnect with any button, in
            // the slot they had); an adapter that does not come up is retried more and more slowly.
            failures = worked || !opened ? 0 : failures + 1;
            const auto retry = std::chrono::milliseconds(worked ? 500 : failures < 10 ? 3000 : 30000);
            if (opened) {
                trace.Line("USB transport lost; adapter restart scheduled in " + std::to_string(retry.count()) + " ms");
                cemuLog_log(LogType::Force, "USB Bluetooth: restarting the adapter in {} ms; press any button on the Wii Remotes to reconnect them", retry.count());
            }
            Wait(wake.load(), retry);
        }
    }
};

UsbBluetoothHost::UsbBluetoothHost() : m_impl(std::make_unique<Impl>()) {}
UsbBluetoothHost::~UsbBluetoothHost() = default;
void UsbBluetoothHost::Shutdown() { m_impl->Shutdown(); }
void UsbBluetoothHost::SetEnabled(bool enabled) {
    if(m_impl->stop) return;
    m_impl->enabled = enabled; ++m_impl->wake; m_impl->condition.notify_all();
}
bool UsbBluetoothHost::Enabled() const { return m_impl->enabled.load(); }
bool UsbBluetoothHost::SetAdapterId(std::string id) {
    if (!ParseAdapterId(id) || m_impl->enabled || m_impl->stop) return false;
    std::scoped_lock lock(m_impl->state->mutex);
    m_impl->state->adapterId = std::move(id);
    return true;
}
void UsbBluetoothHost::RequestSync() {
    { std::scoped_lock lock(m_impl->state->mutex); m_impl->state->session.RequestSync(); }
    ++m_impl->wake; m_impl->condition.notify_all();
}
std::string UsbBluetoothHost::Status() const {
    std::scoped_lock lock(m_impl->state->mutex);
    const auto& state = *m_impl->state;
    return state.link.empty() ? state.status : state.status + "\n" + state.link;
}
std::vector<WiimoteDevicePtr> UsbBluetoothHost::Devices() {
    std::vector<WiimoteDevicePtr> out;
    std::scoped_lock lock(m_impl->state->mutex);
    if (m_impl->state->online) {
        // The session hands out controller slots in connection order (see Session::RefreshSeats), so any
        // saved remote can be any player; a remote keeps its slot for as long as it stays connected.
        for (const auto& remote : m_impl->state->session.Remotes())
            if (remote.Ready() && remote.seat >= 0) out.push_back(std::make_shared<UsbRemote>(m_impl->state, remote.address, size_t(remote.seat)));
    }
    return out;
}
