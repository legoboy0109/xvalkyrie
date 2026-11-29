#include "backends/input/input.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/gameinput/gameinput.hpp"
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <thread>
#include <windows.h>

// GameInput.dll: how a GDK title reads its input. There is one device, a gamepad that is
// always connected, whose readings are what the emulated gamepad reads at the moment the
// title asks. The interfaces are COM ones with the methods in the order of the public
// GameInput header of the first kits.
namespace xv::runtime::modules {
namespace {
using Slot = void *;
constexpr std::uint32_t kind_controller = 0x0000000e, kind_keyboard = 0x00000010,
                        kind_mouse = 0x00000020, kind_gamepad = 0x00040000,
                        kind_ui_navigation = 0x01000000;
constexpr HRESULT reading_not_found = static_cast<HRESULT>(0x838A0003),
                  device_not_found = static_cast<HRESULT>(0x838A0002);
// connected, input and output enabled, synchronized
constexpr std::uint32_t device_connected = 1 | 2 | 4 | 0x40;

struct Object {
    Slot *vtable;
};
template <const char *Name, std::size_t Index>
HRESULT WINAPI unimplemented(void *, std::uint64_t a, std::uint64_t b) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] unimplemented GameInput call: %s slot %zu (%llx, %llx) from %s\n",
                     Name, Index, a, b, detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    return E_NOTIMPL;
}
template <const char *Name, std::size_t... Index>
void fill(Slot *vtable, std::index_sequence<Index...>) {
    ((vtable[Index] = reinterpret_cast<Slot>(&unimplemented<Name, Index>)), ...);
}
HRESULT WINAPI query(Object *self, const GUID *, void **object) {
    if (!object)
        return E_POINTER;
    *object = self;
    return S_OK;
}
ULONG WINAPI reference(Object *) { return 1; }

constexpr char device_name[] = "IGameInputDevice", reading_name[] = "IGameInputReading",
               input_name[] = "IGameInput", dispatcher_name[] = "IGameInputDispatcher";
Slot device_vtable[24], reading_vtable[32], input_vtable[32], dispatcher_vtable[8];
Object device{device_vtable}, input{input_vtable}, dispatcher{dispatcher_vtable};

// GameInputDeviceInfo, as far as a title looks to tell a gamepad: an Xbox controller of the
// Xbox One family that reads as a gamepad and has the four rumble motors. The rest (reports,
// strings, descriptors) is empty.
struct DeviceInfo {
    std::uint32_t size;
    std::uint16_t vendor, product, revision;
    std::uint8_t interface_number, collection;
    std::uint16_t usage_page, usage_id;
    std::uint16_t hardware_version[4], firmware_version[4];
    std::uint8_t device_id[32], root_id[32];
    std::int32_t family;
    std::uint32_t capabilities, supported_input, rumble_motors;
    std::uint8_t rest[896];
};
static_assert(offsetof(DeviceInfo, supported_input) == 104);
DeviceInfo device_info{sizeof(DeviceInfo),
                       0x045e,
                       0x0b12,
                       1,
                       0,
                       0,
                       1,
                       5,
                       {1},
                       {1},
                       {},
                       {},
                       1,
                       8,
                       kind_gamepad | kind_controller | kind_ui_navigation | 2 | 4 | 8,
                       0xf,
                       {}};
const void *WINAPI get_device_info(Object *) { return &device_info; }
std::uint32_t WINAPI get_device_status(Object *) { return device_connected; }
struct BatteryState {
    float charge_rate, max_charge_rate, remaining_capacity, full_charge_capacity;
    std::int32_t status;
};
static_assert(sizeof(BatteryState) == 20);
void WINAPI get_battery_state(Object *, BatteryState *state) {
    if (state)
        *state = {0.f, 0.f, 1.f, 1.f, 2};
}
struct RumbleParams {
    float low_frequency, high_frequency, left_trigger, right_trigger;
};
void WINAPI set_rumble(Object *, const RumbleParams *params) {
    if (params)
        input::set_rumble(params->low_frequency, params->high_frequency);
    else
        input::set_rumble(0.f, 0.f);
}

// One reading: the state at the moment it was asked for
struct Reading {
    Slot *vtable;
    std::atomic<ULONG> references;
    input::GamepadState state;
    std::uint64_t sequence, timestamp;
};
std::uint64_t now() {
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return static_cast<std::uint64_t>(counter.QuadPart) * 1000000 /
           static_cast<std::uint64_t>(frequency.QuadPart);
}
ULONG WINAPI reading_add_ref(Reading *self) { return ++self->references; }
ULONG WINAPI reading_release(Reading *self) {
    const auto left = --self->references;
    if (!left)
        delete self;
    return left;
}
std::uint32_t WINAPI reading_kind(Reading *) { return kind_gamepad | kind_ui_navigation; }
std::uint64_t WINAPI reading_sequence(Reading *self, std::uint32_t) { return self->sequence; }
std::uint64_t WINAPI reading_timestamp(Reading *self) { return self->timestamp; }
void WINAPI reading_device(Reading *, Object **out) {
    if (out)
        *out = &device;
}
std::uint32_t WINAPI no_count(Reading *) { return 0; }
std::uint32_t WINAPI no_array_state(Reading *, std::uint32_t, void *) { return 0; }
// GameInputGamepadState: the buttons two bits lower than the emulated gamepad has them
struct GamepadState {
    std::uint32_t buttons;
    float left_trigger, right_trigger, left_x, left_y, right_x, right_y;
};
bool WINAPI reading_gamepad(Reading *self, GamepadState *state) {
    if (!state)
        return false;
    const auto &read = self->state;
    *state = {read.buttons >> 2, read.left_trigger, read.right_trigger, read.left_x,
              read.left_y,       read.right_x,      read.right_y};
    return true;
}
bool WINAPI reading_ui_navigation(Reading *self, std::uint32_t *buttons_out) {
    if (!buttons_out)
        return false;
    const auto &read = self->state;
    std::uint32_t nav = 0;
    if (read.buttons & input::menu)
        nav |= 0x00000001;
    if (read.buttons & input::view)
        nav |= 0x00000002;
    if (read.buttons & input::a)
        nav |= 0x00000004;
    if (read.buttons & input::b)
        nav |= 0x00000008;
    if ((read.buttons & input::dpad_up) || read.left_y > 0.5f)
        nav |= 0x00000010;
    if ((read.buttons & input::dpad_down) || read.left_y < -0.5f)
        nav |= 0x00000020;
    if ((read.buttons & input::dpad_left) || read.left_x < -0.5f)
        nav |= 0x00000040;
    if ((read.buttons & input::dpad_right) || read.left_x > 0.5f)
        nav |= 0x00000080;
    if (read.buttons & input::x)
        nav |= 0x00000100;
    if (read.buttons & input::y)
        nav |= 0x00000200;
    if (read.left_trigger > 0.5f)
        nav |= 0x00001000;
    if (read.right_trigger > 0.5f)
        nav |= 0x00002000;
    if (read.buttons & input::left_shoulder)
        nav |= 0x00004000;
    if (read.buttons & input::right_shoulder)
        nav |= 0x00008000;
    if (read.right_y > 0.5f)
        nav |= 0x00010000;
    if (read.right_y < -0.5f)
        nav |= 0x00020000;
    if (read.right_x < -0.5f)
        nav |= 0x00040000;
    if (read.right_x > 0.5f)
        nav |= 0x00080000;
    *buttons_out = nav;
    return true;
}
struct MouseState {
    std::uint32_t buttons;
    std::int64_t x, y, wheel_x, wheel_y;
};
bool WINAPI reading_mouse(Reading *, MouseState *state) {
    if (state)
        *state = {};
    return false;
}
bool WINAPI no_state(Reading *, void *) { return false; }

std::atomic<std::uint64_t> sequence{0};
HRESULT WINAPI current_reading(Object *, std::uint32_t kind, Object *wanted, Reading **reading) {
    if (!reading)
        return E_POINTER;
    *reading = nullptr;
    if (!(kind & (kind_gamepad | kind_controller | kind_ui_navigation)) ||
        (wanted && wanted != &device))
        return reading_not_found;
    *reading = new Reading{reading_vtable, 1, input::poll(), ++sequence, now()};
    return S_OK;
}
// the readings before and after one are not kept
HRESULT WINAPI other_reading(Object *, Reading *, std::uint32_t, Object *, Reading **reading) {
    if (reading)
        *reading = nullptr;
    return reading_not_found;
}
std::uint64_t WINAPI current_timestamp(Object *) { return now(); }
std::atomic<std::uint64_t> tokens{0};
using DeviceCallback = void CALLBACK(std::uint64_t token, void *context, Object *device,
                                     std::uint64_t timestamp, std::uint32_t status,
                                     std::uint32_t previous);
HANDLE associated() {
    static const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return event;
}
// The one device is reported once, and never again: it does not come or go. An asynchronous
// enumeration reports it after its association with the user, as a title that registers for
// both expects, or a second later if nobody asks for the association.
HRESULT WINAPI register_device_callback(Object *, Object *, std::uint32_t kind, std::uint32_t,
                                        std::uint32_t enumeration, void *context,
                                        DeviceCallback *callback, std::uint64_t *token) {
    const auto id = ++tokens;
    if (token)
        *token = id;
    if (!callback || !(kind & (kind_gamepad | kind_controller | kind_ui_navigation)))
        return S_OK;
    if (enumeration == 1)
        std::thread([=] {
            WaitForSingleObject(associated(), 1000);
            callback(id, context, &device, now(), device_connected, 0);
        }).detach();
    else
        callback(id, context, &device, now(), device_connected, 0);
    return S_OK;
}
HRESULT WINAPI register_other_callback(Object *, Object *, void *, void *, std::uint64_t *token) {
    if (token)
        *token = ++tokens;
    return S_OK;
}
void WINAPI stop_callback(Object *, std::uint64_t) {}
bool WINAPI unregister_callback(Object *, std::uint64_t, std::uint64_t) { return true; }
void WINAPI set_focus_policy(Object *, std::uint32_t) {}
void WINAPI sync_noop(Object *) {}
void WINAPI sync_state_noop(Object *, bool) {}
bool WINAPI dispatcher_dispatch(Object *, std::uint64_t) { return false; }
HRESULT WINAPI dispatcher_open_wait_handle(Object *, HANDLE *handle) {
    if (!handle)
        return E_POINTER;
    *handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return *handle ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}
HRESULT WINAPI create_dispatcher(Object *, Object **out) {
    if (!out)
        return E_POINTER;
    *out = &dispatcher;
    return S_OK;
}
HRESULT WINAPI create_aggregate_device(Object *, std::uint32_t kind, Object **out) {
    if (!out)
        return E_POINTER;
    const bool supported = (kind & (kind_gamepad | kind_controller | kind_ui_navigation)) != 0;
    *out = supported ? &device : nullptr;
    return supported ? S_OK : device_not_found;
}
HRESULT WINAPI find_device_from_id(Object *, const std::uint8_t *id, Object **out) {
    if (!id || !out)
        return E_POINTER;
    const bool found = !std::memcmp(id, gamepad_device_id, sizeof gamepad_device_id);
    *out = found ? &device : nullptr;
    return found ? S_OK : device_not_found;
}

template <class F> Slot slot(F *function) { return reinterpret_cast<Slot>(function); }
void build() {
    std::memcpy(device_info.device_id, gamepad_device_id, sizeof gamepad_device_id);
    std::memcpy(device_info.root_id, gamepad_device_id, sizeof gamepad_device_id);
    fill<device_name>(device_vtable, std::make_index_sequence<24>{});
    fill<reading_name>(reading_vtable, std::make_index_sequence<32>{});
    fill<input_name>(input_vtable, std::make_index_sequence<32>{});
    fill<dispatcher_name>(dispatcher_vtable, std::make_index_sequence<8>{});
    for (auto *vtable : {device_vtable, input_vtable, dispatcher_vtable}) {
        vtable[0] = slot(&query);
        vtable[1] = vtable[2] = slot(&reference);
    }
    device_vtable[3] = slot(&get_device_info);
    device_vtable[4] = slot(&get_device_status);
    device_vtable[5] = slot(&get_battery_state);
    device_vtable[10] = slot(&set_rumble);
    device_vtable[11] = slot(&sync_state_noop);
    device_vtable[12] = slot(&sync_noop);
    dispatcher_vtable[3] = slot(&dispatcher_dispatch);
    dispatcher_vtable[4] = slot(&dispatcher_open_wait_handle);
    reading_vtable[0] = slot(&query);
    reading_vtable[1] = slot(&reading_add_ref);
    reading_vtable[2] = slot(&reading_release);
    reading_vtable[3] = slot(&reading_kind);
    reading_vtable[4] = slot(&reading_sequence);
    reading_vtable[5] = slot(&reading_timestamp);
    reading_vtable[6] = slot(&reading_device);
    for (const std::size_t count : {8, 10, 12, 14, 17})
        reading_vtable[count] = slot(&no_count);
    for (const std::size_t array_state : {9, 11, 13, 15, 18})
        reading_vtable[array_state] = slot(&no_array_state);
    reading_vtable[16] = slot(&reading_mouse);
    for (const std::size_t state : {19, 20, 21, 23})
        reading_vtable[state] = slot(&no_state);
    reading_vtable[22] = slot(&reading_gamepad);
    reading_vtable[24] = slot(&reading_ui_navigation);
    input_vtable[3] = slot(&current_timestamp);
    input_vtable[4] = slot(&current_reading);
    input_vtable[5] = input_vtable[6] = slot(&other_reading);
    input_vtable[8] = slot(&register_other_callback);
    input_vtable[9] = slot(&register_device_callback);
    input_vtable[10] = input_vtable[11] = slot(&register_other_callback);
    input_vtable[12] = slot(&stop_callback);
    input_vtable[13] = slot(&unregister_callback);
    input_vtable[14] = slot(&create_dispatcher);
    input_vtable[15] = slot(&create_aggregate_device);
    input_vtable[16] = slot(&find_device_from_id);
    input_vtable[21] = slot(&set_focus_policy);
}
HRESULT WINAPI game_input_create(Object **out) {
    if (!out)
        return E_POINTER;
    static const bool built = (build(), true);
    (void)built;
    *out = &input;
    return S_OK;
}
} // namespace

void gamepad_associated() { SetEvent(associated()); }
void install_gameinput(Registry &registry) {
    registry.add("gameinput.dll", "GameInputCreate", reinterpret_cast<void *>(&game_input_create));
    registry.add("gameinput.dll", "#1", reinterpret_cast<void *>(&game_input_create));
}
} // namespace xv::runtime::modules
