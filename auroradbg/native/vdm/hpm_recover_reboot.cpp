// SPDX-License-Identifier: Apache-2.0
//
// Derived from AsahiLinux/macvdmtool main.cpp at
// b22ae518be4a8024fa82fd4309ce1510c2025aec. Modified by Aurora Silicon to
// provide one fixed, bounded, non-serial recovery operation for an inherited
// and wedged DBMa state.

#include "apple_hpm_lib.h"

#include <CoreFoundation/CFNumber.h>
#include <CoreFoundation/CFString.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
constexpr uint64_t kChipAddress = 0;
constexpr uint8_t kModeRegister = 0x03;
constexpr uint8_t kDataRegister = 0x09;
constexpr uint8_t kRxSourceRegister = 0x4d;
constexpr uint8_t kConnectionRegister = 0x3f;
constexpr uint32_t kModeDbma = 'DBMa';
constexpr uint32_t kCommandLock = 'LOCK';
constexpr uint32_t kCommandGaid = 'Gaid';
constexpr uint32_t kCommandVdms = 'VDMs';

class Failure : public std::runtime_error {
  public:
    explicit Failure(const char *message) : std::runtime_error(message) {}
};

class IoObject {
  public:
    explicit IoObject(io_object_t object = IO_OBJECT_NULL) : object_(object) {}
    ~IoObject()
    {
        if (object_ != IO_OBJECT_NULL)
            IOObjectRelease(object_);
    }
    IoObject(const IoObject &) = delete;
    IoObject &operator=(const IoObject &) = delete;

  private:
    io_object_t object_;
};

void append_u32(std::string &output, uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8)
        output.push_back(static_cast<char>((value >> shift) & 0xff));
}

uint32_t read_u32_le(const char *bytes)
{
    return static_cast<uint32_t>(static_cast<uint8_t>(bytes[0])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[3])) << 24);
}

class HpmDevice {
  public:
    explicit HpmDevice(io_service_t service)
    {
        SInt32 score = 0;
        IOReturn status = IOCreatePlugInInterfaceForService(
            service, kAppleHPMLibType, kIOCFPlugInInterfaceID, &plugin_, &score);
        if (status != kIOReturnSuccess)
            throw Failure("IOCreatePlugInInterfaceForService failed");

        HRESULT result = (*plugin_)->QueryInterface(
            plugin_, CFUUIDGetUUIDBytes(kAppleHPMLibInterface),
            reinterpret_cast<LPVOID *>(&device_));
        if (result != S_OK) {
            IODestroyPlugInInterface(plugin_);
            plugin_ = nullptr;
            throw Failure("QueryInterface failed");
        }
    }

    ~HpmDevice() noexcept
    {
        if (entered_dbma_) {
            std::printf("Emergency DBMa exit... ");
            try {
                std::printf(command(kModeDbma, std::string(1, '\0')) == 0 ? "OK\n"
                                                                          : "Failed\n");
            } catch (...) {
                std::printf("Failed\n");
            }
        }
        if (plugin_ != nullptr)
            IODestroyPlugInInterface(plugin_);
    }

    HpmDevice(const HpmDevice &) = delete;
    HpmDevice &operator=(const HpmDevice &) = delete;

    std::string read_register(uint8_t address)
    {
        std::string result(64, '\0');
        uint64_t read_length = 0;
        IOReturn status = (*device_)->Read(device_, kChipAddress, address, result.data(),
                                           result.size(), 0, &read_length);
        if (status != kIOReturnSuccess)
            throw Failure("readRegister failed");
        result.resize(read_length);
        return result;
    }

    int command(uint32_t value, const std::string &arguments = {})
    {
        if (!arguments.empty()) {
            IOReturn status = (*device_)->Write(device_, kChipAddress, kDataRegister,
                                                arguments.data(), arguments.size(), 0);
            if (status != kIOReturnSuccess)
                return -1;
        }
        IOReturn status = (*device_)->Command(device_, kChipAddress, value, 0);
        if (status != kIOReturnSuccess)
            return -1;
        const std::string result = read_register(kDataRegister);
        return result.empty() ? -1 : (static_cast<uint8_t>(result[0]) & 0x0f);
    }

    std::string mode()
    {
        std::string result = read_register(kModeRegister);
        const std::size_t end = result.find('\0');
        if (end != std::string::npos)
            result.resize(end);
        return result;
    }

    void set_entered_dbma(bool entered) { entered_dbma_ = entered; }

  private:
    IOCFPlugInInterface **plugin_ = nullptr;
    AppleHPMLib **device_ = nullptr;
    bool entered_dbma_ = false;
};

uint32_t get_unlock_key()
{
    CFMutableDictionaryRef matching = IOServiceMatching("IOPlatformExpertDevice");
    if (matching == nullptr)
        throw Failure("IOServiceMatching failed (IOPED)");
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (service == IO_OBJECT_NULL)
        throw Failure("IOServiceGetMatchingService failed (IOPED)");
    IoObject service_guard(service);

    io_name_t device_name{};
    if (IORegistryEntryGetName(service, device_name) != kIOReturnSuccess)
        throw Failure("IORegistryEntryGetName failed (IOPED)");
    if (std::strlen(device_name) < 4)
        throw Failure("platform name is too short for ACE unlock key");
    return (static_cast<uint32_t>(device_name[0]) << 24) |
           (static_cast<uint32_t>(device_name[1]) << 16) |
           (static_cast<uint32_t>(device_name[2]) << 8) |
           static_cast<uint32_t>(device_name[3]);
}

std::unique_ptr<HpmDevice> find_rid_zero_device()
{
    CFMutableDictionaryRef matching = IOServiceMatching("AppleHPM");
    if (matching == nullptr)
        throw Failure("IOServiceMatching failed (AppleHPM)");
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) !=
        kIOReturnSuccess)
        throw Failure("IOServiceGetMatchingServices failed (AppleHPM)");
    IoObject iterator_guard(iterator);

    std::unique_ptr<HpmDevice> result;
    for (io_service_t service = IOIteratorNext(iterator); service != IO_OBJECT_NULL;
         service = IOIteratorNext(iterator)) {
        IoObject service_guard(service);
        auto rid_property = static_cast<CFNumberRef>(IORegistryEntryCreateCFProperty(
            service, CFSTR("RID"), kCFAllocatorDefault, 0));
        if (rid_property == nullptr)
            continue;
        int32_t rid = -1;
        const Boolean converted =
            CFNumberGetValue(rid_property, kCFNumberSInt32Type, &rid);
        CFRelease(rid_property);
        if (converted && rid == 0) {
            if (result)
                throw Failure("multiple RID 0 AppleHPM devices found");
            result = std::make_unique<HpmDevice>(service);
        }
    }
    if (!result)
        throw Failure("RID 0 AppleHPM device not found");
    return result;
}

void unlock(HpmDevice &device, uint32_t key)
{
    std::string arguments;
    append_u32(arguments, key);
    if (device.command(kCommandLock, arguments) != 0)
        throw Failure("ACE unlock failed after bounded recovery");
}

void enter_dbma(HpmDevice &device)
{
    if (device.command(kModeDbma, std::string(1, '\1')) != 0 || device.mode() != "DBMa")
        throw Failure("failed to enter owned DBMa mode");
    device.set_entered_dbma(true);
}

bool connection_present(HpmDevice &device)
{
    const std::string status = device.read_register(kConnectionRegister);
    return !status.empty() && (static_cast<uint8_t>(status[0]) & 1u) != 0;
}

void exit_inherited_dbma_or_reset(HpmDevice &device)
{
    std::printf("Inherited DBMa detected; requesting normal exit... ");
    int exit_status = -1;
    try {
        exit_status = device.command(kModeDbma, std::string(1, '\0'));
    } catch (const Failure &) {
    }
    if (exit_status == 0) {
        try {
            if (device.mode() != "DBMa") {
                std::printf("OK\n");
                return;
            }
        } catch (const Failure &) {
        }
    }
    std::printf("wedged\nIssuing one bounded HPM Gaid reset... ");
    if (device.command(kCommandGaid) != 0)
        throw Failure("single HPM Gaid recovery reset failed");
    std::printf("OK\n");

    for (unsigned poll = 0; poll < 40; ++poll) {
        try {
            if (device.mode() != "DBMa" && connection_present(device))
                return;
        } catch (const Failure &) {
        }
        usleep(50000);
    }
    throw Failure("HPM remained in DBMa after single Gaid reset");
}

void send_normal_reboot(HpmDevice &device)
{
    std::string rx = device.read_register(kRxSourceRegister);
    if (rx.empty())
        throw Failure("empty RX source register");
    const uint8_t old_rx_source = static_cast<uint8_t>(rx[0]);

    constexpr uint32_t reboot_vdm[] = {0x05ac8012, 0x00000105, 0x80000000};
    std::string arguments;
    arguments.push_back(static_cast<char>((3u << 4) | 3u));
    for (uint32_t word : reboot_vdm)
        append_u32(arguments, word);
    if (device.command(kCommandVdms, arguments) != 0)
        throw Failure("failed to send normal reboot VDM");

    for (unsigned poll = 0; poll < 16; ++poll) {
        rx = device.read_register(kRxSourceRegister);
        if (rx.size() >= 5 && static_cast<uint8_t>(rx[0]) != old_rx_source) {
            const uint32_t reply = read_u32_le(rx.data() + 1);
            if (reply != (reboot_vdm[0] | 0x40u))
                throw Failure("normal reboot VDM returned a negative reply");
            return;
        }
        usleep(25000);
    }
    throw Failure("normal reboot VDM had no reply");
}

void require_connection(HpmDevice &device)
{
    if (!connection_present(device))
        throw Failure("no RID 0 USB-C target connection detected");
}

int recover_reboot()
{
    const uint32_t key = get_unlock_key();
    auto device = find_rid_zero_device();
    require_connection(*device);

    const std::string initial_mode = device->mode();
    std::printf("Initial HPM mode: %s\n", initial_mode.c_str());
    if (initial_mode == "DBMa")
        exit_inherited_dbma_or_reset(*device);

    unlock(*device, key);
    enter_dbma(*device);
    send_normal_reboot(*device);
    std::printf("Normal reboot VDM acknowledged\n");

    if (device->command(kModeDbma, std::string(1, '\0')) != 0 ||
        device->mode() == "DBMa")
        throw Failure("normal reboot succeeded but owned DBMa exit failed");
    device->set_entered_dbma(false);
    std::printf("Owned DBMa exit: OK\n");
    return 0;
}
} // namespace

int main(int argc, char **)
{
    if (argc != 1) {
        std::fprintf(stderr, "hpm-recover-reboot takes no arguments\n");
        return 64;
    }
    if (geteuid() != 0) {
        std::fprintf(stderr, "hpm-recover-reboot must run as root\n");
        return 77;
    }
    try {
        return recover_reboot();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "hpm-recover-reboot: %s\n", error.what());
        return 74;
    }
}
