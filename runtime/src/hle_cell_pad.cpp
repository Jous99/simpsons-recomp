// cellPad: one DualShock 3 in port 0, read from the first XInput controller or, failing that, the keyboard.
// On Android, from the device's own controls or a paired controller (android_main.cpp passes their events).
//
// Keyboard: arrows = D-pad, Enter = START, Backspace = SELECT, Z = cross, X = circle, A = square, S = triangle,
// Q / W = L1 / R1, 1 / 2 = L2 / R2. For unattended runs, --autopress presses START and cross in turns.
#ifdef _WIN32
#include <windows.h>
#include <xinput.h>
#else
#include <android/input.h>
#include <android/keycodes.h>
#include <chrono>
#include <mutex>
#endif

#include <algorithm>
#include <cstdlib>

#include "hle.h"
#include "rsx.h"

namespace rt {

int g_autopress_seconds = 0;
int g_autopress_stop_seconds = 0;

namespace {

constexpr uint32_t kMaxPads = 127;
constexpr uint32_t CELL_PAD_ERROR_INVALID_PARAMETER = 0x80121104;
constexpr uint32_t CELL_PAD_ERROR_NO_DEVICE = 0x80121107;

// Digital button bits, CELL_PAD_BTN_OFFSET_DIGITAL1 (word 2) and DIGITAL2 (word 3).
constexpr uint16_t kSelect = 0x01, kL3 = 0x02, kR3 = 0x04, kStart = 0x08, kUp = 0x10, kRight = 0x20, kDown = 0x40,
                   kLeft = 0x80;
constexpr uint16_t kL2 = 0x01, kR2 = 0x02, kL1 = 0x04, kR1 = 0x08, kTriangle = 0x10, kCircle = 0x20, kCross = 0x40,
                   kSquare = 0x80;

struct State {
    uint16_t digital1 = 0, digital2 = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
    uint8_t l2 = 0, r2 = 0;
};


#ifdef _WIN32
uint8_t stick(SHORT v, bool invert) {
    int x = (v + 32768) >> 8;
    return static_cast<uint8_t>(invert ? 255 - x : x);
}

State read_xinput(bool& connected) {
    State s;
    XINPUT_STATE xs{};
    connected = XInputGetState(0, &xs) == ERROR_SUCCESS;
    if (!connected) return s;
    const XINPUT_GAMEPAD& g = xs.Gamepad;
    auto b = [&](WORD mask) { return (g.wButtons & mask) != 0; };
    if (b(XINPUT_GAMEPAD_BACK)) s.digital1 |= kSelect;
    if (b(XINPUT_GAMEPAD_LEFT_THUMB)) s.digital1 |= kL3;
    if (b(XINPUT_GAMEPAD_RIGHT_THUMB)) s.digital1 |= kR3;
    if (b(XINPUT_GAMEPAD_START)) s.digital1 |= kStart;
    if (b(XINPUT_GAMEPAD_DPAD_UP)) s.digital1 |= kUp;
    if (b(XINPUT_GAMEPAD_DPAD_RIGHT)) s.digital1 |= kRight;
    if (b(XINPUT_GAMEPAD_DPAD_DOWN)) s.digital1 |= kDown;
    if (b(XINPUT_GAMEPAD_DPAD_LEFT)) s.digital1 |= kLeft;
    if (b(XINPUT_GAMEPAD_A)) s.digital2 |= kCross;
    if (b(XINPUT_GAMEPAD_B)) s.digital2 |= kCircle;
    if (b(XINPUT_GAMEPAD_X)) s.digital2 |= kSquare;
    if (b(XINPUT_GAMEPAD_Y)) s.digital2 |= kTriangle;
    if (b(XINPUT_GAMEPAD_LEFT_SHOULDER)) s.digital2 |= kL1;
    if (b(XINPUT_GAMEPAD_RIGHT_SHOULDER)) s.digital2 |= kR1;
    s.l2 = g.bLeftTrigger;
    s.r2 = g.bRightTrigger;
    if (s.l2 > 30) s.digital2 |= kL2;
    if (s.r2 > 30) s.digital2 |= kR2;
    s.lx = stick(g.sThumbLX, false);
    s.ly = stick(g.sThumbLY, true);
    s.rx = stick(g.sThumbRX, false);
    s.ry = stick(g.sThumbRY, true);
    return s;
}

State read_keyboard() {
    State s;
    // Only while the game window or this program's console has the focus, so typing elsewhere does not reach
    // the game.
    HWND console = GetConsoleWindow();
    if (!rsx::window_has_focus() && (!console || GetForegroundWindow() != console)) return s;
    auto k = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (k(VK_BACK)) s.digital1 |= kSelect;
    if (k(VK_RETURN)) s.digital1 |= kStart;
    if (k(VK_UP)) s.digital1 |= kUp;
    if (k(VK_RIGHT)) s.digital1 |= kRight;
    if (k(VK_DOWN)) s.digital1 |= kDown;
    if (k(VK_LEFT)) s.digital1 |= kLeft;
    if (k('Z')) s.digital2 |= kCross;
    if (k('X')) s.digital2 |= kCircle;
    if (k('A')) s.digital2 |= kSquare;
    if (k('S')) s.digital2 |= kTriangle;
    if (k('Q')) s.digital2 |= kL1;
    if (k('W')) s.digital2 |= kR1;
    if (k('1')) { s.digital2 |= kL2; s.l2 = 255; }
    if (k('2')) { s.digital2 |= kR2; s.r2 = 255; }
    return s;
}

uint64_t now_ms() { return GetTickCount64(); }
#else
std::mutex g_android_lock;
State g_android;  // as the last input events left it

uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

State read_pad() {
#ifdef _WIN32
    bool connected = false;
    State s = read_xinput(connected);
    if (!connected) s = read_keyboard();
#else
    State s;
    {
        std::lock_guard lock(g_android_lock);
        s = g_android;
    }
#endif
    // Unattended runs: press START and then cross for a moment, in turns, every g_autopress_seconds.
    static const auto start = now_ms();
    if (g_autopress_seconds > 0 && (!g_autopress_stop_seconds || now_ms() - start < 1000ull * g_autopress_stop_seconds)) {
        uint64_t ms = now_ms() - start, period = 1000ull * g_autopress_seconds;
        if (ms % period < 150) s.digital1 |= (ms / period) % 2 ? 0 : kStart;
        if (ms % period < 150 && (ms / period) % 2) s.digital2 |= kCross;
    } else if (g_autopress_seconds > 0 && std::getenv("SIMPSONS_AUTOPLAY")) {
        // After --autopress-stop, for testing fights: walk (turning every 2 s) and punch (square) twice a second.
        uint64_t ms = now_ms() - start;
        static const uint8_t dirs[4][2] = {{128, 0}, {255, 128}, {128, 255}, {0, 128}};
        s.lx = dirs[(ms / 2000) % 4][0];
        s.ly = dirs[(ms / 2000) % 4][1];
        if (ms % 500 < 100) s.digital2 |= kSquare;
    }
    return s;
}

// Connection reporting follows the hardware (and RPCS3): cellPadInit starts with every port disconnected, and the
// pad is noticed a moment later, so the first cellPadGetInfo after cellPadInit sees nothing. The game relies on
// this: right after cellPadInit it records which ports are already connected *without* raising its connect
// event, and its player manager, created later, only learns about a pad from that event. Reporting the pad at
// once leaves player 1 without a controller ("please reconnect your controller").
constexpr uint8_t CELL_PAD_STATUS_CONNECTED = 0x1, CELL_PAD_STATUS_ASSIGN_CHANGES = 0x2;
uint32_t g_info_calls = 0;     // cellPadGetInfo calls since cellPadInit
uint8_t g_port0_status = 0;    // as last reported

void cellPadInit(ppu::Context& ctx) {
    g_info_calls = 0;
    g_port0_status = 0;
    ctx.r[3] = CELL_OK;
}

void cellPadEnd(ppu::Context& ctx) { ctx.r[3] = CELL_OK; }

// CellPadInfo: u32 max_connect, u32 now_connect, u32 system_info, u16 vendor_id[127], u16 product_id[127],
// u8 status[127].
void cellPadGetInfo(ppu::Context& ctx) {
    uint32_t info = arg32(ctx, 0);
    if (!info) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    std::memset(ppu::host(info), 0, 12 + 2 * kMaxPads * 2 + kMaxPads);
    ppu::write32(info, 7);
    if (g_info_calls++ == 0) { ctx.r[3] = CELL_OK; return; }  // not noticed yet
    // ASSIGN_CHANGES accompanies the first report after the connection changes.
    uint8_t status = CELL_PAD_STATUS_CONNECTED | (g_port0_status ? 0 : CELL_PAD_STATUS_ASSIGN_CHANGES);
    g_port0_status = CELL_PAD_STATUS_CONNECTED;
    ppu::write32(info + 4, 1);
    ppu::write16(info + 12, 0x054C);                 // Sony
    ppu::write16(info + 12 + 2 * kMaxPads, 0x0268);  // DUALSHOCK 3
    ppu::write8(info + 12 + 4 * kMaxPads, status);
    ctx.r[3] = CELL_OK;
}

// CellPadData: s32 len, u16 button[64].
void cellPadGetData(ppu::Context& ctx) {
    uint32_t port = arg32(ctx, 0), data = arg32(ctx, 1);
    if (!data) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    if (port != 0) { ctx.r[3] = CELL_PAD_ERROR_NO_DEVICE; return; }
    State s = read_pad();
    uint16_t w[24] = {};
    w[1] = (0x7 << 4) | (24 / 2);
    w[2] = s.digital1;
    w[3] = s.digital2;
    w[4] = s.rx;
    w[5] = s.ry;
    w[6] = s.lx;
    w[7] = s.ly;
    // Pressure: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2.
    auto p = [](bool on) { return static_cast<uint16_t>(on ? 255 : 0); };
    w[8] = p(s.digital1 & kRight);
    w[9] = p(s.digital1 & kLeft);
    w[10] = p(s.digital1 & kUp);
    w[11] = p(s.digital1 & kDown);
    w[12] = p(s.digital2 & kTriangle);
    w[13] = p(s.digital2 & kCircle);
    w[14] = p(s.digital2 & kCross);
    w[15] = p(s.digital2 & kSquare);
    w[16] = p(s.digital2 & kL1);
    w[17] = p(s.digital2 & kR1);
    w[18] = s.l2;
    w[19] = s.r2;
    w[20] = 512;  // motion sensors at rest
    w[21] = 399;
    w[22] = 512;
    w[23] = 512;
    ppu::write32(data, 24);
    for (int i = 0; i < 24; i++) ppu::write16(data + 4 + 2 * i, w[i]);
    ctx.r[3] = CELL_OK;
}

void cellPadInfoSensorMode(ppu::Context& ctx) { ctx.r[3] = 0; }  // the sensors are off

}  // namespace

#ifndef _WIN32
// Android key and motion events (android_main.cpp). Returns true if the event was the pad's.
bool android_pad_event(const AInputEvent* event) {
    std::lock_guard lock(g_android_lock);
    State& s = g_android;
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY) {
        bool down = AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN;
        if (AKeyEvent_getAction(event) != AKEY_EVENT_ACTION_DOWN && AKeyEvent_getAction(event) != AKEY_EVENT_ACTION_UP)
            return false;
        auto set = [down](uint16_t& word, uint16_t bit) { word = down ? (word | bit) : (word & ~bit); };
        switch (AKeyEvent_getKeyCode(event)) {
        // Android names the face buttons by the Xbox layout: A is the bottom one (cross).
        case AKEYCODE_BUTTON_A: set(s.digital2, kCross); break;
        case AKEYCODE_BUTTON_B: set(s.digital2, kCircle); break;
        case AKEYCODE_BUTTON_X: set(s.digital2, kSquare); break;
        case AKEYCODE_BUTTON_Y: set(s.digital2, kTriangle); break;
        case AKEYCODE_BUTTON_L1: set(s.digital2, kL1); break;
        case AKEYCODE_BUTTON_R1: set(s.digital2, kR1); break;
        case AKEYCODE_BUTTON_L2: set(s.digital2, kL2); s.l2 = down ? 255 : 0; break;
        case AKEYCODE_BUTTON_R2: set(s.digital2, kR2); s.r2 = down ? 255 : 0; break;
        case AKEYCODE_BUTTON_THUMBL: set(s.digital1, kL3); break;
        case AKEYCODE_BUTTON_THUMBR: set(s.digital1, kR3); break;
        case AKEYCODE_BUTTON_START: set(s.digital1, kStart); break;
        case AKEYCODE_BUTTON_SELECT: set(s.digital1, kSelect); break;
        case AKEYCODE_DPAD_UP: set(s.digital1, kUp); break;
        case AKEYCODE_DPAD_DOWN: set(s.digital1, kDown); break;
        case AKEYCODE_DPAD_LEFT: set(s.digital1, kLeft); break;
        case AKEYCODE_DPAD_RIGHT: set(s.digital1, kRight); break;
        default: return false;
        }
        return true;
    }
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        (AInputEvent_getSource(event) & (AINPUT_SOURCE_JOYSTICK | AINPUT_SOURCE_GAMEPAD))) {
        auto axis = [event](int32_t a) { return AMotionEvent_getAxisValue(event, a, 0); };
        auto stick = [](float v) { return static_cast<uint8_t>(std::clamp(128.0f + v * 127.5f, 0.0f, 255.0f)); };
        auto trigger = [](float v) { return static_cast<uint8_t>(std::clamp(v * 255.0f, 0.0f, 255.0f)); };
        s.lx = stick(axis(AMOTION_EVENT_AXIS_X));
        s.ly = stick(axis(AMOTION_EVENT_AXIS_Y));
        s.rx = stick(axis(AMOTION_EVENT_AXIS_Z));
        s.ry = stick(axis(AMOTION_EVENT_AXIS_RZ));
        s.l2 = trigger(std::max(axis(AMOTION_EVENT_AXIS_LTRIGGER), axis(AMOTION_EVENT_AXIS_BRAKE)));
        s.r2 = trigger(std::max(axis(AMOTION_EVENT_AXIS_RTRIGGER), axis(AMOTION_EVENT_AXIS_GAS)));
        s.digital2 = static_cast<uint16_t>((s.digital2 & ~(kL2 | kR2)) | (s.l2 > 30 ? kL2 : 0) | (s.r2 > 30 ? kR2 : 0));
        // Many controllers report the D-pad as the HAT axes.
        float hx = axis(AMOTION_EVENT_AXIS_HAT_X), hy = axis(AMOTION_EVENT_AXIS_HAT_Y);
        static bool hat_dpad = false;  // only once seen, so a D-pad sent as keys is left alone
        hat_dpad = hat_dpad || hx < -0.5f || hx > 0.5f || hy < -0.5f || hy > 0.5f;
        if (hat_dpad)
            s.digital1 = static_cast<uint16_t>((s.digital1 & ~(kLeft | kRight | kUp | kDown)) | (hx < -0.5f ? kLeft : 0) |
                                           (hx > 0.5f ? kRight : 0) | (hy < -0.5f ? kUp : 0) | (hy > 0.5f ? kDown : 0));
        return true;
    }
    return false;
}
#endif

void register_cell_pad() {
    hle_register("cellPadInit", cellPadInit);
    hle_register("cellPadEnd", cellPadEnd);
    hle_register("cellPadGetInfo", cellPadGetInfo);
    hle_register("cellPadGetData", cellPadGetData);
    hle_register("cellPadInfoSensorMode", cellPadInfoSensorMode);
}

}  // namespace rt
