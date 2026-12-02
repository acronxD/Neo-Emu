// OS1-Keymapper v2.1 — Commercial-Grade Raw-Input Touch & Mouse-Aim Engine + Live Visual HUD Overlay
//
// Upgrades in v2.1 (fixes multi-key + fire aim-lock in Free Fire MAX / BGMI):
//   1. Seamless Fire-Aim Handoff ("auto" / "fire_drag" / "separate", live toggle via F9):
//      - On Right Fire button (lmb_x >= 0.45): LMB lifts Slot 1 cleanly and drives full 2D aim
//        (left/right + up/down + drag-headshot Y-boost + 360° edge recenter) directly on Slot 2!
//      - On LMB release: 6ms Unity commit gap guarantees Slot 1 acquires a fresh TouchPhase.Began.
//      - On Left Fire button / BGMI ("separate"): Slot 2 stays strictly static while Slot 1 aims.
//   2. Smart Active-Anchor Aim Engine: lands on first mouse move, stays continuous while moving,
//      lifts cleanly after 450ms stillness so Slot 1 never becomes a stale ghost pointer during
//      multi-key combos or UI overlays.
//   3. Zero per-tick mutex/heap churn (atomic profile version), cached emulator HWND lookup
//      (zero 30Hz EnumWindows stalls on WM_INPUT thread), and stuck-key-proof Alt/UP hooks.
//   4. Lock-free 1000Hz Raw Input accumulator + atomic kTouchSkipSync multi-slot SYN_REPORT batching
//      + GDI+ transparent HUD overlay + F8 drag-to-edit + JSON save.
//
// Build (MSVC x64):
//   cl /O2 /W3 /EHsc /std:c++17 os1_keymapper.cpp /Fe:os1_keymapper.exe ^
//      user32.lib gdi32.lib gdiplus.lib ws2_32.lib winmm.lib

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "winmm.lib")

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kFastInputMagic = 0x47454D55u;  // 'GEMU'
constexpr uint16_t kDefaultPort = 28765;
constexpr float kNormMax = 32767.0f;
constexpr int kMaxSlots = 10;

enum FastInputType : uint8_t {
    kFastInputGyroOverride = 1,
    kFastInputRotationTarget = 2,
    kFastInputAccelOverride = 3,
    kFastInputTouchSlot = 4,
    kFastInputKeyEvent = 5,
};

constexpr uint8_t kTouchDown = 0x01;
constexpr uint8_t kTouchSkipSync = 0x02;
constexpr uint8_t kTouchNormalized = 0x04;

enum class Orientation : int {
    Native0 = 0,       // ROTATION_0 (Native Landscape 1920x1080 gaming panel or Portrait 0°)
    LandscapeCCW = 1,  // ROTATION_90 (Portrait 1080x1920 panel rotated CCW to landscape)
    LandscapeCW = 2,   // ROTATION_270 (Portrait 1080x1920 panel rotated CW to landscape)
};

enum class FireMode : int {
    Auto = 0,      // Right Fire (lmb_x >= 0.45) -> FireDrag handoff; Left Fire (<0.45) -> Separate
    FireDrag = 1,  // Seamless handoff: LMB lifts Slot 1 & drags Slot 2 in full 2D (X+Y)
    Separate = 2,  // Static LMB tap (Slot 2) + independent Aim (Slot 1)
};

const char* fireModeKey(FireMode m) {
    switch (m) {
        case FireMode::FireDrag: return "fire_drag";
        case FireMode::Separate: return "separate";
        default:                 return "auto";
    }
}

const char* fireModeLabel(FireMode m, float lmbX) {
    switch (m) {
        case FireMode::FireDrag: return "FireDrag";
        case FireMode::Separate: return "Separate";
        default:                 return (lmbX >= 0.45f) ? "Auto:FireDrag" : "Auto:Separate";
    }
}

bool useFireDragHandoff(FireMode m, float lmbX) {
    if (m == FireMode::FireDrag) return true;
    if (m == FireMode::Separate) return false;
    return lmbX >= 0.45f;
}

#pragma pack(push, 1)
struct FastInputPacket {
    uint32_t magic;
    uint8_t type;
    uint8_t flags;
    uint16_t slot;
    float a;
    float b;
    float c;
};
#pragma pack(pop)
static_assert(sizeof(FastInputPacket) == 20, "FastInputPacket must be 20 bytes");

struct KeyTouchBind {
    int vk = 0;
    std::string keyName;
    std::string label;
    float x = 0.5f;
    float y = 0.5f;
};

struct Profile {
    std::string name = "Free Fire MAX";
    std::string filePath;
    Orientation orientation = Orientation::Native0;
    int pollHz = 125;

    // Slot 0: Virtual Joystick
    float joyX = 0.145f;
    float joyY = 0.760f;
    float joyRadius = 0.088f;
    float joySprintY = 0.510f;

    // Slot 1: Mouse Aim active anchor (clean HUD-free right-center safe zone)
    float aimX = 0.620f;
    float aimY = 0.410f;
    float aimBoxRadiusX = 0.175f;
    float aimBoxRadiusY = 0.200f;
    float mouseSensX = 0.00050f;
    float mouseSensY = 0.00068f;
    float yRatio = 1.00f;
    float dragFireBoost = 0.35f;  // Free Fire upward headshot Y-boost on Slot 2 in FireDrag mode
    FireMode fireMode = FireMode::Auto;
    float gyroScale = 0.016f;

    // Slot 2 = LMB Fire, Slot 3 = RMB Scope
    float lmbX = 0.870f, lmbY = 0.740f;
    float rmbX = 0.935f, rmbY = 0.495f;

    // Aim-lock toggle key (default ESC, changeable to any keyboard/mouse key in F8 Edit Mode)
    std::string aimToggleKey = "ESC";
    int aimToggleVk = VK_ESCAPE;

    // Mouse wheel quick taps
    std::string wheelUpKey = "1";
    std::string wheelDownKey = "2";
    int wheelUpVk = '1';
    int wheelDownVk = '2';

    std::vector<KeyTouchBind> binds;
};

// ---------------- Key Name <-> VK Bidirectional Mapping & JSON Load / Save ----------------

int keyNameToVK(const std::string& raw) {
    std::string k = raw;
    for (char& c : k) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    if (k.size() == 1) {
        char c = k[0];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return static_cast<int>(c);
        switch (c) {
            case '`': case '~': return VK_OEM_3;
            case '-': return VK_OEM_MINUS;
            case '=': return VK_OEM_PLUS;
            case '[': return VK_OEM_4;
            case ']': return VK_OEM_6;
            case '\\': return VK_OEM_5;
            case ';': return VK_OEM_1;
            case '\'': return VK_OEM_7;
            case ',': return VK_OEM_COMMA;
            case '.': return VK_OEM_PERIOD;
            case '/': return VK_OEM_2;
            default: break;
        }
    }
    static const std::unordered_map<std::string, int> kMap = {
        {"ESC", VK_ESCAPE},        {"ESCAPE", VK_ESCAPE},
        {"TILDE", VK_OEM_3},       {"GRAVE", VK_OEM_3},       {"BACKTICK", VK_OEM_3},
        {"SPACE", VK_SPACE},       {"SPC", VK_SPACE},
        {"SHIFT", VK_LSHIFT},      {"LSHIFT", VK_LSHIFT},     {"RSHIFT", VK_RSHIFT},
        {"CTRL", VK_LCONTROL},     {"LCTRL", VK_LCONTROL},    {"RCTRL", VK_RCONTROL},
        {"ALT", VK_LMENU},         {"LALT", VK_LMENU},        {"RALT", VK_RMENU},
        {"TAB", VK_TAB},           {"CAPS", VK_CAPITAL},      {"CAPSLOCK", VK_CAPITAL},
        {"ENTER", VK_RETURN},      {"RETURN", VK_RETURN},
        {"BACK", VK_BACK},         {"BACKSPACE", VK_BACK},
        {"INS", VK_INSERT},        {"INSERT", VK_INSERT},
        {"DEL", VK_DELETE},        {"DELETE", VK_DELETE},
        {"HOME", VK_HOME},         {"END", VK_END},
        {"PGUP", VK_PRIOR},        {"PAGEUP", VK_PRIOR},
        {"PGDN", VK_NEXT},         {"PAGEDOWN", VK_NEXT},
        {"UP", VK_UP},             {"DOWN", VK_DOWN},
        {"LEFT", VK_LEFT},         {"RIGHT", VK_RIGHT},
        {"F1", VK_F1},   {"F2", VK_F2},   {"F3", VK_F3},   {"F4", VK_F4},
        {"F5", VK_F5},   {"F6", VK_F6},   {"F7", VK_F7},   {"F8", VK_F8},
        {"F9", VK_F9},   {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
        {"NUM0", VK_NUMPAD0}, {"NUM1", VK_NUMPAD1}, {"NUM2", VK_NUMPAD2},
        {"NUM3", VK_NUMPAD3}, {"NUM4", VK_NUMPAD4}, {"NUM5", VK_NUMPAD5},
        {"NUM6", VK_NUMPAD6}, {"NUM7", VK_NUMPAD7}, {"NUM8", VK_NUMPAD8},
        {"NUM9", VK_NUMPAD9}, {"NUM*", VK_MULTIPLY}, {"NUM+", VK_ADD},
        {"NUM-", VK_SUBTRACT}, {"NUM.", VK_DECIMAL}, {"NUM/", VK_DIVIDE},
        {"BSLASH", VK_OEM_5},      {"QUOTE", VK_OEM_7},       {"MINUS", VK_OEM_MINUS},
        {"EQUALS", VK_OEM_PLUS},   {"LBRACKET", VK_OEM_4},    {"RBRACKET", VK_OEM_6},
        {"SEMI", VK_OEM_1},        {"COMMA", VK_OEM_COMMA},   {"PERIOD", VK_OEM_PERIOD},
        {"SLASH", VK_OEM_2},
        {"XBUTTON1", VK_XBUTTON1}, {"MB4", VK_XBUTTON1},
        {"XBUTTON2", VK_XBUTTON2}, {"MB5", VK_XBUTTON2},
        {"MBUTTON", VK_MBUTTON},   {"MMB", VK_MBUTTON},
    };
    auto it = kMap.find(k);
    if (it != kMap.end()) return it->second;
    if (k.size() > 3 && k.rfind("VK_", 0) == 0) {
        char* end = nullptr;
        long v = strtol(k.c_str() + 3, &end, 16);
        if (end != k.c_str() + 3 && v > 0 && v < 255) return static_cast<int>(v);
    }
    return 0;
}

std::string vkToKeyName(int vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1, static_cast<char>(vk));
    }
    switch (vk) {
        case VK_ESCAPE:     return "ESC";
        case VK_OEM_3:      return "~";
        case VK_SPACE:      return "SPACE";
        case VK_LSHIFT:     return "LSHIFT";
        case VK_RSHIFT:     return "RSHIFT";
        case VK_SHIFT:      return "LSHIFT";
        case VK_LCONTROL:   return "LCTRL";
        case VK_RCONTROL:   return "RCTRL";
        case VK_CONTROL:    return "LCTRL";
        case VK_LMENU:      return "LALT";
        case VK_RMENU:      return "RALT";
        case VK_MENU:       return "LALT";
        case VK_TAB:        return "TAB";
        case VK_CAPITAL:    return "CAPS";
        case VK_RETURN:     return "ENTER";
        case VK_BACK:       return "BACK";
        case VK_INSERT:     return "INS";
        case VK_DELETE:     return "DEL";
        case VK_HOME:       return "HOME";
        case VK_END:        return "END";
        case VK_PRIOR:      return "PGUP";
        case VK_NEXT:       return "PGDN";
        case VK_UP:         return "UP";
        case VK_DOWN:       return "DOWN";
        case VK_LEFT:       return "LEFT";
        case VK_RIGHT:      return "RIGHT";
        case VK_F1:  return "F1";  case VK_F2:  return "F2";  case VK_F3:  return "F3";
        case VK_F4:  return "F4";  case VK_F5:  return "F5";  case VK_F6:  return "F6";
        case VK_F7:  return "F7";  case VK_F8:  return "F8";  case VK_F9:  return "F9";
        case VK_F10: return "F10"; case VK_F11: return "F11"; case VK_F12: return "F12";
        case VK_NUMPAD0: return "NUM0"; case VK_NUMPAD1: return "NUM1";
        case VK_NUMPAD2: return "NUM2"; case VK_NUMPAD3: return "NUM3";
        case VK_NUMPAD4: return "NUM4"; case VK_NUMPAD5: return "NUM5";
        case VK_NUMPAD6: return "NUM6"; case VK_NUMPAD7: return "NUM7";
        case VK_NUMPAD8: return "NUM8"; case VK_NUMPAD9: return "NUM9";
        case VK_MULTIPLY: return "NUM*"; case VK_ADD: return "NUM+";
        case VK_SUBTRACT: return "NUM-"; case VK_DECIMAL: return "NUM.";
        case VK_DIVIDE:   return "NUM/";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_PLUS:   return "=";
        case VK_OEM_4:      return "[";
        case VK_OEM_6:      return "]";
        case VK_OEM_5:      return "BSLASH";
        case VK_OEM_1:      return ";";
        case VK_OEM_7:      return "'";
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_2:      return "/";
        case VK_XBUTTON1:   return "XBUTTON1";
        case VK_XBUTTON2:   return "XBUTTON2";
        case VK_MBUTTON:    return "MBUTTON";
        default: {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "VK_%02X", vk & 0xFF);
            return buf;
        }
    }
}

std::string shortKeyBadge(const std::string& keyTxt) {
    if (keyTxt == "SPACE") return "SPC";
    if (keyTxt == "XBUTTON1") return "MB4";
    if (keyTxt == "XBUTTON2") return "MB5";
    if (keyTxt == "MBUTTON") return "MMB";
    if (keyTxt == "CAPSLOCK" || keyTxt == "CAPS") return "CAP";
    if (keyTxt == "LSHIFT" || keyTxt == "SHIFT") return "LSH";
    if (keyTxt == "RSHIFT") return "RSH";
    if (keyTxt == "LCTRL" || keyTxt == "CTRL") return "LCT";
    if (keyTxt == "RCTRL") return "RCT";
    if (keyTxt == "LALT" || keyTxt == "ALT") return "ALT";
    if (keyTxt == "RALT") return "RAL";
    if (keyTxt == "BSLASH") return "\\";
    if (keyTxt == "ENTER") return "ENT";
    if (keyTxt == "BACK" || keyTxt == "BACKSPACE") return "BSP";
    if (keyTxt.size() > 4) return keyTxt.substr(0, 4);
    return keyTxt;
}

std::string escapeJsonString(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 4);
    for (char c : in) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out += c;
    }
    return out;
}

bool extractJsonString(const std::string& text, const std::string& key, std::string& out) {
    std::string pat = "\"" + key + "\"";
    size_t p = text.find(pat);
    if (p == std::string::npos) return false;
    p = text.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p = text.find('"', p + 1);
    if (p == std::string::npos) return false;
    std::string res;
    size_t i = p + 1;
    while (i < text.size()) {
        char c = text[i++];
        if (c == '\\' && i < text.size()) {
            res += text[i++];
        } else if (c == '"') {
            out = std::move(res);
            return true;
        } else {
            res += c;
        }
    }
    return false;
}

bool extractJsonFloat(const std::string& text, const std::string& key, float& out) {
    std::string pat = "\"" + key + "\"";
    size_t p = text.find(pat);
    if (p == std::string::npos) return false;
    p = text.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    const char* start = text.c_str() + p + 1;
    char* end = nullptr;
    float v = strtof(start, &end);
    if (end == start) return false;
    out = v;
    return true;
}

const char* orientKey(Orientation o) {
    switch (o) {
        case Orientation::LandscapeCCW: return "landscape_ccw";
        case Orientation::LandscapeCW:  return "landscape_cw";
        default:                        return "native";
    }
}

const char* orientLabel(Orientation o) {
    switch (o) {
        case Orientation::LandscapeCCW: return "Land 90";
        case Orientation::LandscapeCW:  return "Land 270";
        default:                        return "Native 0";
    }
}

bool loadProfileFromFile(const std::string& path, Profile& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();

    Profile p;
    p.filePath = path;
    extractJsonString(text, "name", p.name);
    std::string orient;
    if (extractJsonString(text, "orientation", orient)) {
        if (orient == "landscape_ccw") p.orientation = Orientation::LandscapeCCW;
        else if (orient == "landscape_cw") p.orientation = Orientation::LandscapeCW;
        else p.orientation = Orientation::Native0;
    }
    float hz = static_cast<float>(p.pollHz);
    if (extractJsonFloat(text, "poll_hz", hz)) {
        p.pollHz = std::clamp(static_cast<int>(hz), 60, 250);
    }
    extractJsonFloat(text, "joy_x", p.joyX);
    extractJsonFloat(text, "joy_y", p.joyY);
    extractJsonFloat(text, "joy_radius", p.joyRadius);
    extractJsonFloat(text, "joy_sprint_y", p.joySprintY);
    extractJsonFloat(text, "aim_x", p.aimX);
    extractJsonFloat(text, "aim_y", p.aimY);
    extractJsonFloat(text, "aim_box_rx", p.aimBoxRadiusX);
    extractJsonFloat(text, "aim_box_ry", p.aimBoxRadiusY);
    extractJsonFloat(text, "mouse_sens_x", p.mouseSensX);
    extractJsonFloat(text, "mouse_sens_y", p.mouseSensY);
    extractJsonFloat(text, "y_ratio", p.yRatio);
    extractJsonFloat(text, "drag_fire_boost", p.dragFireBoost);
    std::string fm;
    if (extractJsonString(text, "fire_mode", fm)) {
        if (fm == "fire_drag") p.fireMode = FireMode::FireDrag;
        else if (fm == "separate") p.fireMode = FireMode::Separate;
        else p.fireMode = FireMode::Auto;
    }
    extractJsonFloat(text, "gyro_scale", p.gyroScale);
    extractJsonFloat(text, "lmb_x", p.lmbX);
    extractJsonFloat(text, "lmb_y", p.lmbY);
    extractJsonFloat(text, "rmb_x", p.rmbX);
    extractJsonFloat(text, "rmb_y", p.rmbY);
    std::string toggleKey;
    if (extractJsonString(text, "aim_toggle_key", toggleKey)) {
        int tvk = keyNameToVK(toggleKey);
        if (tvk != 0) {
            p.aimToggleVk = tvk;
            p.aimToggleKey = vkToKeyName(tvk);
        }
    }
    extractJsonString(text, "wheel_up_key", p.wheelUpKey);
    extractJsonString(text, "wheel_down_key", p.wheelDownKey);
    p.wheelUpVk = keyNameToVK(p.wheelUpKey);
    p.wheelDownVk = keyNameToVK(p.wheelDownKey);

    size_t bpos = text.find("\"binds\"");
    if (bpos != std::string::npos) {
        size_t arrStart = text.find('[', bpos);
        size_t arrEnd = (arrStart != std::string::npos) ? text.find(']', arrStart) : std::string::npos;
        if (arrStart != std::string::npos && arrEnd != std::string::npos) {
            size_t cur = arrStart;
            while (true) {
                size_t os = text.find('{', cur);
                if (os == std::string::npos || os >= arrEnd) break;
                size_t oe = text.find('}', os);
                if (oe == std::string::npos || oe >= arrEnd) break;
                std::string obj = text.substr(os, oe - os + 1);
                KeyTouchBind kb;
                if (extractJsonString(obj, "key", kb.keyName) &&
                    extractJsonFloat(obj, "x", kb.x) &&
                    extractJsonFloat(obj, "y", kb.y)) {
                    extractJsonString(obj, "label", kb.label);
                    kb.vk = keyNameToVK(kb.keyName);
                    if (kb.vk != 0) p.binds.push_back(kb);
                }
                cur = oe + 1;
            }
        }
    }
    out = std::move(p);
    return true;
}

bool saveProfileToFile(const Profile& p) {
    if (p.filePath.empty()) return false;
    std::ofstream f(p.filePath, std::ios::trunc);
    if (!f) return false;
    f << std::fixed;
    f << "{\n";
    f << "  \"name\": \"" << p.name << "\",\n";
    f << "  \"orientation\": \"" << orientKey(p.orientation) << "\",\n";
    f << "  \"poll_hz\": " << p.pollHz << ",\n";
    f << std::setprecision(4);
    f << "  \"joy_x\": " << p.joyX << ",\n";
    f << "  \"joy_y\": " << p.joyY << ",\n";
    f << "  \"joy_radius\": " << p.joyRadius << ",\n";
    f << "  \"joy_sprint_y\": " << p.joySprintY << ",\n";
    f << "  \"aim_x\": " << p.aimX << ",\n";
    f << "  \"aim_y\": " << p.aimY << ",\n";
    f << "  \"aim_box_rx\": " << p.aimBoxRadiusX << ",\n";
    f << "  \"aim_box_ry\": " << p.aimBoxRadiusY << ",\n";
    f << std::setprecision(5);
    f << "  \"mouse_sens_x\": " << p.mouseSensX << ",\n";
    f << "  \"mouse_sens_y\": " << p.mouseSensY << ",\n";
    f << std::setprecision(3);
    f << "  \"y_ratio\": " << p.yRatio << ",\n";
    f << "  \"drag_fire_boost\": " << p.dragFireBoost << ",\n";
    f << "  \"fire_mode\": \"" << fireModeKey(p.fireMode) << "\",\n";
    f << "  \"gyro_scale\": " << p.gyroScale << ",\n";
    f << std::setprecision(4);
    f << "  \"lmb_x\": " << p.lmbX << ",\n";
    f << "  \"lmb_y\": " << p.lmbY << ",\n";
    f << "  \"rmb_x\": " << p.rmbX << ",\n";
    f << "  \"rmb_y\": " << p.rmbY << ",\n";
    f << "  \"aim_toggle_key\": \"" << escapeJsonString(p.aimToggleKey) << "\",\n";
    f << "  \"wheel_up_key\": \"" << escapeJsonString(p.wheelUpKey) << "\",\n";
    f << "  \"wheel_down_key\": \"" << escapeJsonString(p.wheelDownKey) << "\",\n";
    f << "  \"binds\": [\n";
    for (size_t i = 0; i < p.binds.size(); ++i) {
        const auto& b = p.binds[i];
        f << "    { \"key\": \"" << escapeJsonString(b.keyName)
          << "\", \"label\": \"" << escapeJsonString(b.label)
          << "\", \"x\": " << std::setprecision(4) << b.x
          << ", \"y\": " << b.y << " }" << (i + 1 < p.binds.size() ? "," : "") << "\n";
    }
    f << "  ]\n}\n";
    return true;
}

// ---------------- UDP FastInput Bridge ----------------

class UdpBridge {
public:
    bool init(uint16_t port) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ == INVALID_SOCKET) return false;
        // Larger send buffer so bursts never drop
        int sndBuf = 65536;
        setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        addr_.sin_family = AF_INET;
        addr_.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr_.sin_addr);
        return true;
    }

    void shutdown() {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        WSACleanup();
    }

    struct TouchCmd {
        uint16_t slot = 0;
        float lx = 0.5f;
        float ly = 0.5f;
        bool down = false;
        float pressure = 512.0f;
    };

    // Sends a whole multi-touch frame atomically: skipSync=true for 0..N-2, skipSync=false for N-1
    void sendBatch(const std::vector<TouchCmd>& batch, Orientation orient) {
        if (batch.empty() || sock_ == INVALID_SOCKET) return;
        for (size_t i = 0; i < batch.size(); ++i) {
            const bool skipSync = (i + 1 < batch.size());
            sendTouch(batch[i].slot, batch[i].lx, batch[i].ly, batch[i].down,
                      orient, skipSync, batch[i].pressure);
        }
    }

    void sendTouch(uint16_t slot, float lx, float ly, bool down, Orientation orient,
                   bool skipSync = false, float pressure = 512.0f) {
        lx = std::clamp(lx, 0.002f, 0.998f);
        ly = std::clamp(ly, 0.002f, 0.998f);
        float nx = 0.0f, ny = 0.0f;
        switch (orient) {
            case Orientation::LandscapeCCW:
                nx = (1.0f - ly) * kNormMax;
                ny = lx * kNormMax;
                break;
            case Orientation::LandscapeCW:
                nx = ly * kNormMax;
                ny = (1.0f - lx) * kNormMax;
                break;
            case Orientation::Native0:
                nx = lx * kNormMax;
                ny = ly * kNormMax;
                break;
        }
        FastInputPacket pkt{};
        pkt.magic = kFastInputMagic;
        pkt.type = kFastInputTouchSlot;
        pkt.flags = static_cast<uint8_t>((down ? kTouchDown : 0) |
                                         (skipSync ? kTouchSkipSync : 0) |
                                         kTouchNormalized);
        pkt.slot = slot;
        pkt.a = nx;
        pkt.b = ny;
        pkt.c = pressure;
        sendto(sock_, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
               reinterpret_cast<const sockaddr*>(&addr_), sizeof(addr_));
        packetsSent_.fetch_add(1, std::memory_order_relaxed);
    }

    void sendGyro(float gx, float gy, float gz) {
        if (sock_ == INVALID_SOCKET) return;
        FastInputPacket pkt{};
        pkt.magic = kFastInputMagic;
        pkt.type = kFastInputGyroOverride;
        pkt.a = gx;
        pkt.b = gy;
        pkt.c = gz;
        sendto(sock_, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
               reinterpret_cast<const sockaddr*>(&addr_), sizeof(addr_));
    }

    uint64_t packetsSent() const { return packetsSent_.load(std::memory_order_relaxed); }

private:
    SOCKET sock_ = INVALID_SOCKET;
    sockaddr_in addr_{};
    std::atomic<uint64_t> packetsSent_{0};
};

// ---------------- Emulator Window Detection ----------------

bool isEmulatorWindow(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    char exe[MAX_PATH] = {};
    DWORD sz = MAX_PATH;
    bool ok = QueryFullProcessImageNameA(h, 0, exe, &sz) != 0;
    CloseHandle(h);
    if (!ok) return false;
    std::string e(exe);
    for (char& c : e) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (e.find("neo-emulator") == std::string::npos &&
        e.find("qemu-system") == std::string::npos &&
        e.find("emulator.exe") == std::string::npos) {
        return false;
    }
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    return (rc.right - rc.left) >= 300 && (rc.bottom - rc.top) >= 200;
}

HWND findEmulatorWindow() {
    struct FindCtx { HWND best = nullptr; int bestArea = 0; } ctx;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<FindCtx*>(lp);
        if (isEmulatorWindow(hwnd)) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int area = (rc.right - rc.left) * (rc.bottom - rc.top);
            if (area > c->bestArea) {
                c->bestArea = area;
                c->best = hwnd;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

// ---------------- Global Engine State ----------------

UdpBridge gUdp;
std::mutex gProfileMtx;
std::atomic<uint32_t> gProfileVersion{1};
std::vector<std::string> gProfilePaths;
int gActiveProfileIdx = 0;
Profile gProfile;

std::atomic<bool> gRunning{true};
std::atomic<bool> gAimActive{false};
std::atomic<bool> gAltFreeCursor{false};
std::atomic<bool> gEditMode{false};
std::atomic<bool> gGyroAim{false};
std::atomic<int> gOverlayStyle{1};  // 0=Hidden, 1=Subtle, 2=Bright
std::atomic<float> gSensMul{1.0f};
std::atomic<float> gYRatioMul{1.0f};
std::atomic<bool> gOverlayDirty{true};
std::atomic<bool> gForceReleaseAll{false};
std::atomic<bool> gPendingAimToggle{false};
std::atomic<int> gPendingSwitchProfile{-1};
std::atomic<bool> gPendingEditToggle{false};

// Lock-free 1000Hz raw mouse accumulator (written by WM_INPUT, consumed by tickLoop)
std::atomic<int32_t> gRawDx{0};
std::atomic<int32_t> gRawDy{0};

// Lock-free key / mouse button state (written by LL hooks, read by tickLoop — ZERO mutex in hooks!)
std::array<std::atomic<bool>, 256> gKeyState{};
std::atomic<bool> gLmbState{false};
std::atomic<bool> gRmbState{false};
std::atomic<int32_t> gWheelDelta{0};

// Fast lookup bitmap for gameplay keys (updated under gProfileMtx, read atomically in hook)
std::array<std::atomic<bool>, 256> gMappedVkMask{};

// Configurable Aim-Lock toggle key (default VK_ESCAPE; changeable in F8 HUD Edit Mode)
std::atomic<int> gAimToggleVk{VK_ESCAPE};
std::atomic<bool> gToggleKeyHeld{false};
std::atomic<bool> gToggleKeySwallowed{false};
std::atomic<bool> gF1BackupHeld{false};

// Overlay & Hooks
HHOOK gKbdHook = nullptr;
HHOOK gMouseHook = nullptr;
HWND gMsgHwnd = nullptr;
HWND gOverlayHwnd = nullptr;
HWND gEmuHwnd = nullptr;
RECT gOverlayScreenRect{0, 0, 0, 0};
std::string gToastText;
Clock::time_point gToastUntil{};

// Custom window messages (posted lock-free from LL hooks to overlay UI thread)
constexpr UINT kMsgOs1KeymapperQuit = WM_APP + 101;
constexpr UINT kMsgCaptureKey       = WM_APP + 102;
constexpr UINT kMsgDeleteSelected   = WM_APP + 103;

// Editor state (UI thread owned; gCaptureMode read atomically in LL hooks)
enum class DragKind { None, Joy, Aim, Lmb, Rmb, Bind };
enum class CaptureMode : int { None = 0, ToggleKey = 1, BindKey = 2 };
DragKind gDragKind = DragKind::None;
int gDragBindIdx = -1;
int gSelectedBindIdx = -1;
bool gCaptureBindIsNew = false;
int gCustomSpawnSeq = 0;
std::atomic<int> gCaptureMode{0};

// Clickable Edit Mode toolbar rectangles (overlay client pixel coords)
Gdiplus::RectF gBtnAddRect{};
Gdiplus::RectF gBtnLockKeyRect{};
Gdiplus::RectF gBtnRebindRect{};
Gdiplus::RectF gBtnDeleteRect{};
Gdiplus::RectF gBtnSaveRect{};
Gdiplus::RectF gSelCloseRect{};
bool gHasSelCloseRect = false;

// Multi-touch per-slot emitter state (owned exclusively by tickLoop!)
struct SlotEmitState {
    bool down = false;
    float x = 0.0f;
    float y = 0.0f;
};
std::array<SlotEmitState, kMaxSlots> gSlotSent{};

struct DynKeySlot {
    int vk = 0;
    float x = 0.0f;
    float y = 0.0f;
    bool active = false;
    Clock::time_point autoReleaseAt{};
    bool timedTap = false;
};
std::array<DynKeySlot, 6> gDynSlots{};  // Slots 4..9

// Aim anchor state machine (owned exclusively by tickLoop!)
enum class AimState { Idle, DownSettle, Anchored, RecenterWaitUp, RecenterWaitDown };
AimState gAimState = AimState::Idle;
float gAimCurX = 0.62f, gAimCurY = 0.41f;
float gBufDx = 0.0f, gBufDy = 0.0f;
Clock::time_point gRecenterTimer{};
Clock::time_point gLastAimMoveTime{};
Clock::time_point gAimHandoffWaitUntil{};

// Joystick state (owned by tickLoop)
bool gJoyActive = false;
float gJoyCurX = 0.145f, gJoyCurY = 0.760f;

// LMB Fire / Fire-Drag Aim state machine (Slot 2, owned by tickLoop)
enum class LmbState { Idle, DownSettle, Held, RecenterWaitUp, RecenterWaitDown };
LmbState gLmbStateMachine = LmbState::Idle;
float gLmbCurX = 0.870f, gLmbCurY = 0.740f;
Clock::time_point gLmbTimer{};

// RMB state (Slot 3)
bool gRmbActive = false;

void showToast(const std::string& msg, int ms = 1800) {
    std::lock_guard<std::mutex> lk(gProfileMtx);
    gToastText = msg;
    gToastUntil = Clock::now() + std::chrono::milliseconds(ms);
    gOverlayDirty.store(true, std::memory_order_release);
}

void rebuildMappedVkMaskLocked() {
    const int tvk = (gProfile.aimToggleVk > 0 && gProfile.aimToggleVk < 256)
                        ? gProfile.aimToggleVk
                        : VK_ESCAPE;
    gAimToggleVk.store(tvk, std::memory_order_release);
    for (int i = 0; i < 256; ++i) gMappedVkMask[i].store(false, std::memory_order_relaxed);
    gMappedVkMask['W'].store(true, std::memory_order_relaxed);
    gMappedVkMask['A'].store(true, std::memory_order_relaxed);
    gMappedVkMask['S'].store(true, std::memory_order_relaxed);
    gMappedVkMask['D'].store(true, std::memory_order_relaxed);
    gMappedVkMask[VK_LSHIFT].store(true, std::memory_order_relaxed);
    for (const auto& b : gProfile.binds) {
        if (b.vk > 0 && b.vk < 256 && b.vk != tvk) {
            gMappedVkMask[b.vk].store(true, std::memory_order_relaxed);
        }
    }
}

bool isEmulatorForeground() {
    HWND emu = gEmuHwnd;
    if (!emu || !IsWindow(emu)) {
        emu = findEmulatorWindow();
        gEmuHwnd = emu;
    }
    if (!emu || !IsWindowVisible(emu) || IsIconic(emu)) return false;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    if (fg == emu || fg == gOverlayHwnd) return true;
    if (GetAncestor(fg, GA_ROOT) == emu) return true;
    return false;
}

std::string getAimToggleKeyName() {
    std::lock_guard<std::mutex> lk(gProfileMtx);
    return gProfile.aimToggleKey.empty() ? "ESC" : gProfile.aimToggleKey;
}

void cancelPendingCaptureUIThread(bool removeIfPlaceholder) {
    int mode = gCaptureMode.exchange(static_cast<int>(CaptureMode::None), std::memory_order_acq_rel);
    if (mode == static_cast<int>(CaptureMode::BindKey) && removeIfPlaceholder && gCaptureBindIsNew) {
        std::lock_guard<std::mutex> lk(gProfileMtx);
        if (gSelectedBindIdx >= 0 && gSelectedBindIdx < static_cast<int>(gProfile.binds.size()) &&
            gProfile.binds[gSelectedBindIdx].vk == 0) {
            gProfile.binds.erase(gProfile.binds.begin() + gSelectedBindIdx);
            gSelectedBindIdx = -1;
            rebuildMappedVkMaskLocked();
            gProfileVersion.fetch_add(1, std::memory_order_release);
        }
    }
    gCaptureBindIsNew = false;
    gOverlayDirty.store(true, std::memory_order_release);
}

HWND getEmulatorViewportWindow(HWND topHwnd) {
    if (!topHwnd || !IsWindow(topHwnd)) return nullptr;
    HWND vp = reinterpret_cast<HWND>(GetPropA(topHwnd, "OS1_VIEWPORT_HWND"));
    if (vp && IsWindow(vp)) {
        RECT rc{};
        if (GetClientRect(vp, &rc) && (rc.right - rc.left) >= 200 && (rc.bottom - rc.top) >= 150) {
            return vp;
        }
    }
    return topHwnd;
}

void updateCursorLock(bool lock) {
    if (lock) {
        HWND target = gEmuHwnd;
        if (!target || !IsWindow(target)) target = findEmulatorWindow();
        HWND vp = getEmulatorViewportWindow(target);
        RECT rc{};
        if (vp && GetClientRect(vp, &rc)) {
            POINT tl{rc.left, rc.top};
            POINT br{rc.right, rc.bottom};
            ClientToScreen(vp, &tl);
            ClientToScreen(vp, &br);
            int cx = (tl.x + br.x) / 2;
            int cy = (tl.y + br.y) / 2;
            RECT clip{cx - 2, cy - 2, cx + 2, cy + 2};
            ClipCursor(&clip);
            SetCursorPos(cx, cy);
        }
        while (ShowCursor(FALSE) >= 0) {}
    } else {
        ClipCursor(nullptr);
        while (ShowCursor(TRUE) < 0) {}
    }
}

void setAimModeUIThread(bool enable) {
    if (gEditMode.load()) enable = false;
    bool prev = gAimActive.exchange(enable);
    if (prev == enable) return;
    gAltFreeCursor.store(false);
    if (enable) {
        gRawDx.store(0, std::memory_order_relaxed);
        gRawDy.store(0, std::memory_order_relaxed);
        updateCursorLock(true);
        std::string tk = shortKeyBadge(getAimToggleKeyName());
        showToast("AIM LOCKED (" + tk + " unlock, Hold Alt free cursor)", 1400);
    } else {
        updateCursorLock(false);
        gForceReleaseAll.store(true, std::memory_order_release);
        for (int i = 0; i < 256; ++i) gKeyState[i].store(false, std::memory_order_relaxed);
        gLmbState.store(false, std::memory_order_relaxed);
        gRmbState.store(false, std::memory_order_relaxed);
        showToast("PAUSED — Desktop Mouse Active", 1200);
    }
    gOverlayDirty.store(true, std::memory_order_release);
}

void setEditModeUIThread(bool enable) {
    bool prev = gEditMode.exchange(enable);
    if (prev == enable) return;
    if (enable) {
        setAimModeUIThread(false);
        gCaptureMode.store(static_cast<int>(CaptureMode::None), std::memory_order_release);
        gCaptureBindIsNew = false;
        gSelectedBindIdx = -1;
        if (gOverlayStyle.load() == 0) gOverlayStyle.store(2);
        if (gOverlayHwnd) {
            LONG_PTR ex = GetWindowLongPtrA(gOverlayHwnd, GWL_EXSTYLE);
            SetWindowLongPtrA(gOverlayHwnd, GWL_EXSTYLE, ex & ~WS_EX_TRANSPARENT);
        }
        showToast("HUD EDIT MODE — Add/Drag/Rebind buttons or change Lock Key, F8 to Save", 3800);
    } else {
        cancelPendingCaptureUIThread(true);
        gDragKind = DragKind::None;
        gDragBindIdx = -1;
        gSelectedBindIdx = -1;
        if (gOverlayHwnd) {
            LONG_PTR ex = GetWindowLongPtrA(gOverlayHwnd, GWL_EXSTYLE);
            SetWindowLongPtrA(gOverlayHwnd, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT);
        }
        bool saved = false;
        {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            // Strip any unbound placeholder entries before saving
            gProfile.binds.erase(
                std::remove_if(gProfile.binds.begin(), gProfile.binds.end(),
                               [](const KeyTouchBind& b) { return b.vk == 0; }),
                gProfile.binds.end());
            rebuildMappedVkMaskLocked();
            saved = saveProfileToFile(gProfile);
        }
        gProfileVersion.fetch_add(1, std::memory_order_release);
        showToast(saved ? "HUD Layout & Hotkeys Saved!" : "Edit Exited (unsaved)", 1600);
    }
    gOverlayDirty.store(true, std::memory_order_release);
}

void switchProfileUIThread(int idx) {
    if (idx < 0 || idx >= static_cast<int>(gProfilePaths.size())) return;
    Profile np;
    if (loadProfileFromFile(gProfilePaths[idx], np)) {
        std::string pname;
        {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            gActiveProfileIdx = idx;
            gProfile = std::move(np);
            pname = gProfile.name;
            rebuildMappedVkMaskLocked();
        }
        gProfileVersion.fetch_add(1, std::memory_order_release);
        gForceReleaseAll.store(true, std::memory_order_release);
        showToast("Profile: " + pname, 1600);
        gOverlayDirty.store(true, std::memory_order_release);
    }
}

// ---------------- Lock-Free Low-Level Hooks (ZERO Mutex!) ----------------

LRESULT CALLBACK lowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const int vk = static_cast<int>(kb->vkCode);
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        const int toggleVk = gAimToggleVk.load(std::memory_order_acquire);

        // ---- F8 Visual HUD Edit Mode key interception ----
        if (gEditMode.load(std::memory_order_relaxed)) {
            const int cap = gCaptureMode.load(std::memory_order_acquire);
            if (cap != static_cast<int>(CaptureMode::None)) {
                if (isDown) {
                    if (vk == VK_F8) {
                        setEditModeUIThread(false);
                        return 1;
                    }
                    if (gOverlayHwnd) {
                        PostMessageA(gOverlayHwnd, kMsgCaptureKey, static_cast<WPARAM>(vk), 0);
                    }
                    return 1;
                }
                if (isUp) return 1;
            } else if (isDown) {
                if (vk == VK_F8 || vk == VK_ESCAPE) {
                    setEditModeUIThread(false);
                    return 1;
                }
                if (vk == VK_DELETE && gOverlayHwnd) {
                    PostMessageA(gOverlayHwnd, kMsgDeleteSelected, 0, 0);
                    return 1;
                }
            }
            return CallNextHookEx(gKbdHook, nCode, wParam, lParam);
        }

        // Hold Left Alt to temporarily free cursor while in Aim Mode (unless user bound LALT as Lock Key)
        if (vk == VK_LMENU && toggleVk != VK_LMENU && gAimActive.load(std::memory_order_relaxed)) {
            if (isDown && !gAltFreeCursor.exchange(true)) {
                updateCursorLock(false);
                for (int i = 0; i < 256; ++i) gKeyState[i].store(false, std::memory_order_relaxed);
                gLmbState.store(false, std::memory_order_relaxed);
                gRmbState.store(false, std::memory_order_relaxed);
                gForceReleaseAll.store(true, std::memory_order_release);
                gOverlayDirty.store(true, std::memory_order_release);
                return 1;
            }
            if (isUp && gAltFreeCursor.exchange(false)) {
                gRawDx.store(0, std::memory_order_relaxed);
                gRawDy.store(0, std::memory_order_relaxed);
                updateCursorLock(true);
                gOverlayDirty.store(true, std::memory_order_release);
                return 1;
            }
            return 1;
        }

        // Configurable Aim-Lock Toggle Key (default ESC, leading-edge only, foreground-safe!)
        if (vk == toggleVk) {
            if (isUp) {
                gToggleKeyHeld.store(false, std::memory_order_relaxed);
                if (gToggleKeySwallowed.exchange(false, std::memory_order_relaxed)) {
                    return 1;
                }
            } else if (isDown) {
                const bool currentlyLocked = gAimActive.load(std::memory_order_relaxed);
                if (currentlyLocked || isEmulatorForeground()) {
                    gToggleKeySwallowed.store(true, std::memory_order_relaxed);
                    if (!gToggleKeyHeld.exchange(true, std::memory_order_relaxed)) {
                        setAimModeUIThread(!currentlyLocked);
                    }
                    return 1;
                }
            }
        }

        // Backup F1 toggle (only when F1 is not the primary lock key and not bound to a custom button)
        if (vk == VK_F1 && toggleVk != VK_F1 && !gMappedVkMask[VK_F1].load(std::memory_order_relaxed)) {
            if (isUp) {
                gF1BackupHeld.store(false, std::memory_order_relaxed);
            } else if (isDown && (gAimActive.load(std::memory_order_relaxed) || isEmulatorForeground())) {
                if (!gF1BackupHeld.exchange(true, std::memory_order_relaxed)) {
                    setAimModeUIThread(!gAimActive.load(std::memory_order_relaxed));
                }
                return 1;
            }
        }

        if (isDown) {
            // Emergency ESC unlock when Aim is locked with a non-ESC toggle key (unless ESC is bound as custom button)
            if (vk == VK_ESCAPE && toggleVk != VK_ESCAPE &&
                !gMappedVkMask[VK_ESCAPE].load(std::memory_order_relaxed) &&
                gAimActive.load(std::memory_order_relaxed)) {
                setAimModeUIThread(false);
                return 1;
            }
            if (vk == VK_F2) { switchProfileUIThread(0); return 1; }
            if (vk == VK_F3 && gProfilePaths.size() > 1) { switchProfileUIThread(1); return 1; }
            if (vk == VK_F4) {
                bool ng = !gGyroAim.load();
                gGyroAim.store(ng);
                if (!ng) gUdp.sendGyro(0, 0, 0);
                showToast(ng ? "Hybrid Gyro Aim: ON" : "Hybrid Gyro Aim: OFF");
                return 1;
            }
            if (vk == VK_F5) {
                switchProfileUIThread(gActiveProfileIdx);
                return 1;
            }
            if (vk == VK_F6) {
                std::lock_guard<std::mutex> lk(gProfileMtx);
                int next = (static_cast<int>(gProfile.orientation) + 1) % 3;
                gProfile.orientation = static_cast<Orientation>(next);
                gProfileVersion.fetch_add(1, std::memory_order_release);
                gForceReleaseAll.store(true, std::memory_order_release);
                gToastText = std::string("Orientation: ") + orientLabel(gProfile.orientation);
                gToastUntil = Clock::now() + std::chrono::milliseconds(1500);
                gOverlayDirty.store(true, std::memory_order_release);
                return 1;
            }
            if (vk == VK_F7) {
                int s = (gOverlayStyle.load() + 1) % 3;
                gOverlayStyle.store(s);
                showToast(s == 0 ? "Overlay: Hidden" : (s == 1 ? "Overlay: Subtle" : "Overlay: Bright"), 900);
                return 1;
            }
            if (vk == VK_F8) {
                setEditModeUIThread(!gEditMode.load());
                return 1;
            }
            if (vk == VK_F9) {
                std::string label;
                {
                    std::lock_guard<std::mutex> lk(gProfileMtx);
                    int next = (static_cast<int>(gProfile.fireMode) + 1) % 3;
                    gProfile.fireMode = static_cast<FireMode>(next);
                    label = fireModeLabel(gProfile.fireMode, gProfile.lmbX);
                }
                gProfileVersion.fetch_add(1, std::memory_order_release);
                gForceReleaseAll.store(true, std::memory_order_release);
                showToast("Fire-Aim Mode: " + label, 1800);
                return 1;
            }
            if ((vk == VK_OEM_4 || vk == VK_OEM_6) &&
                !gMappedVkMask[vk].load(std::memory_order_relaxed)) {  // [ / ] (+ Shift for Y-axis ratio!)
                bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                float step = (vk == VK_OEM_6) ? 0.10f : -0.10f;
                if (shift) {
                    float ny = std::clamp(gYRatioMul.load() + step, 0.4f, 2.5f);
                    gYRatioMul.store(ny);
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "Y-Axis Headshot Ratio: %.2fx", ny);
                    showToast(buf);
                } else {
                    float ns = std::clamp(gSensMul.load() + step, 0.2f, 3.5f);
                    gSensMul.store(ns);
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "Mouse Sensitivity: %.2fx", ns);
                    showToast(buf);
                }
                return 1;
            }
        }

        if (vk > 0 && vk < 256 && gMappedVkMask[vk].load(std::memory_order_relaxed)) {
            if (gAimActive.load(std::memory_order_relaxed) &&
                !gAltFreeCursor.load(std::memory_order_relaxed)) {
                if (isDown || isUp) {
                    gKeyState[vk].store(isDown, std::memory_order_relaxed);
                    return 1;  // Swallow PC key so Android ONLY sees native multi-touch!
                }
            } else if (isUp) {
                // Never allow a mapped key to stay stuck down if released during Alt or unlock
                gKeyState[vk].store(false, std::memory_order_relaxed);
            }
        }
    }
    return CallNextHookEx(gKbdHook, nCode, wParam, lParam);
}

LRESULT CALLBACK lowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        // Resolve extra/middle mouse buttons to VK for key capture, lock-toggle, and custom binds
        int extraVk = 0;
        bool extraDown = false, extraUp = false;
        if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            extraVk = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
            extraDown = (wParam == WM_XBUTTONDOWN);
            extraUp   = (wParam == WM_XBUTTONUP);
        } else if (wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP) {
            extraVk   = VK_MBUTTON;
            extraDown = (wParam == WM_MBUTTONDOWN);
            extraUp   = (wParam == WM_MBUTTONUP);
        }

        // Capture MB4 / MB5 / MMB during Edit Mode key-capture
        if (extraVk != 0 && gEditMode.load(std::memory_order_relaxed) &&
            gCaptureMode.load(std::memory_order_acquire) != static_cast<int>(CaptureMode::None)) {
            if (extraDown && gOverlayHwnd) {
                PostMessageA(gOverlayHwnd, kMsgCaptureKey, static_cast<WPARAM>(extraVk), 0);
            }
            return 1;
        }

        // Allow MB4 / MB5 / MMB as the configurable Aim-Lock Toggle Key!
        const int toggleVk = gAimToggleVk.load(std::memory_order_acquire);
        if (extraVk != 0 && extraVk == toggleVk && !gEditMode.load(std::memory_order_relaxed)) {
            if (extraUp) {
                gToggleKeyHeld.store(false, std::memory_order_relaxed);
                if (gToggleKeySwallowed.exchange(false, std::memory_order_relaxed)) return 1;
            } else if (extraDown) {
                const bool currentlyLocked = gAimActive.load(std::memory_order_relaxed);
                if (currentlyLocked || isEmulatorForeground()) {
                    gToggleKeySwallowed.store(true, std::memory_order_relaxed);
                    if (!gToggleKeyHeld.exchange(true, std::memory_order_relaxed)) {
                        setAimModeUIThread(!currentlyLocked);
                    }
                    return 1;
                }
            }
        }

        const bool aimOn = gAimActive.load(std::memory_order_relaxed) &&
                           !gAltFreeCursor.load(std::memory_order_relaxed);
        if (!aimOn) {
            // Always clear button releases even while Alt is held / paused
            if (wParam == WM_LBUTTONUP) gLmbState.store(false, std::memory_order_relaxed);
            else if (wParam == WM_RBUTTONUP) gRmbState.store(false, std::memory_order_relaxed);
            else if (extraUp && extraVk != 0) gKeyState[extraVk].store(false, std::memory_order_relaxed);
            return CallNextHookEx(gMouseHook, nCode, wParam, lParam);
        }
        switch (wParam) {
            case WM_MOUSEMOVE:
                // ZERO locks! WM_INPUT captures raw deltas lock-free.
                return 1;
            case WM_LBUTTONDOWN:
                gLmbState.store(true, std::memory_order_relaxed);
                return 1;
            case WM_LBUTTONUP:
                gLmbState.store(false, std::memory_order_relaxed);
                return 1;
            case WM_RBUTTONDOWN:
                gRmbState.store(true, std::memory_order_relaxed);
                return 1;
            case WM_RBUTTONUP:
                gRmbState.store(false, std::memory_order_relaxed);
                return 1;
            case WM_XBUTTONDOWN:
            case WM_XBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP: {
                if (extraVk != 0 && gMappedVkMask[extraVk].load(std::memory_order_relaxed)) {
                    gKeyState[extraVk].store(extraDown, std::memory_order_relaxed);
                    return 1;
                }
                break;
            }
            case WM_MOUSEWHEEL: {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
                short delta = static_cast<short>(HIWORD(ms->mouseData));
                gWheelDelta.fetch_add(delta > 0 ? 1 : -1, std::memory_order_relaxed);
                return 1;
            }
            default:
                break;
        }
    }
    return CallNextHookEx(gMouseHook, nCode, wParam, lParam);
}

// Live status bitmask published on gMsgHwnd ("OS1_KM_FLAGS") for OS-1 Emulator sidebar flyout:
//   bit 0     : Aim Active
//   bit 1     : Edit Mode
//   bit 2     : Gyro Aim ON
//   bits 4..5 : FireMode (0=Auto, 1=FireDrag, 2=Separate)
//   bits 6..7 : Overlay Style (0=Hidden, 1=Subtle, 2=Bright)
//   bits 8..11: Active Profile Index (0=Free Fire MAX, 1=BGMI)
//   bit 12    : Effective FireDrag active (resolved Auto)
void publishKeymapperStatusProp() {
    if (!gMsgHwnd) return;
    uintptr_t bits = 0;
    if (gAimActive.load(std::memory_order_relaxed)) bits |= (1u << 0);
    if (gEditMode.load(std::memory_order_relaxed)) bits |= (1u << 1);
    if (gGyroAim.load(std::memory_order_relaxed)) bits |= (1u << 2);
    int ov = std::clamp(gOverlayStyle.load(std::memory_order_relaxed), 0, 2);
    bits |= (static_cast<uintptr_t>(ov) & 3u) << 6;
    {
        std::lock_guard<std::mutex> lk(gProfileMtx);
        bits |= (static_cast<uintptr_t>(gProfile.fireMode) & 3u) << 4;
        bits |= (static_cast<uintptr_t>(std::clamp(gActiveProfileIdx, 0, 15)) & 15u) << 8;
        if (useFireDragHandoff(gProfile.fireMode, gProfile.lmbX)) bits |= (1u << 12);
    }
    SetPropA(gMsgHwnd, "OS1_KM_FLAGS", reinterpret_cast<HANDLE>(bits | (1u << 15)));
}

LRESULT CALLBACK rawInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLOSE || msg == kMsgOs1KeymapperQuit) {
        gRunning.store(false, std::memory_order_release);
        setAimModeUIThread(false);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_INPUT) {
        if (gAimActive.load(std::memory_order_relaxed) &&
            !gAltFreeCursor.load(std::memory_order_relaxed)) {
            UINT dwSize = sizeof(RAWINPUT);
            RAWINPUT raw{};
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw,
                                &dwSize, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
                if (raw.header.dwType == RIM_TYPEMOUSE &&
                    (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    if (raw.data.mouse.lLastX != 0)
                        gRawDx.fetch_add(raw.data.mouse.lLastX, std::memory_order_relaxed);
                    if (raw.data.mouse.lLastY != 0)
                        gRawDy.fetch_add(raw.data.mouse.lLastY, std::memory_order_relaxed);
                }
            }
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

// ---------------- High-Precision 125Hz Change-Only Multi-Touch Engine ----------------

float subtlePressure(uint32_t seed) {
    return 496.0f + static_cast<float>((seed * 1664525u + 1013904223u) & 31u);
}

void queueSlotIfChanged(std::vector<UdpBridge::TouchCmd>& batch, uint16_t slot,
                        float x, float y, bool down, float pressure) {
    auto& st = gSlotSent[slot];
    if (!down) {
        if (!st.down) return;
        st.down = false;
        batch.push_back({slot, st.x, st.y, false, 0.0f});
        return;
    }
    const float eps = 0.00005f;  // ~0.1 px precision on 1920x1080
    if (!st.down || std::fabs(x - st.x) > eps || std::fabs(y - st.y) > eps) {
        st.down = true;
        st.x = x;
        st.y = y;
        batch.push_back({slot, x, y, true, pressure});
    }
}

void releaseAllSlots(Orientation orient) {
    std::vector<UdpBridge::TouchCmd> batch;
    for (uint16_t s = 0; s < kMaxSlots; ++s) {
        if (gSlotSent[s].down) {
            gSlotSent[s].down = false;
            batch.push_back({s, gSlotSent[s].x, gSlotSent[s].y, false, 0.0f});
        }
    }
    gUdp.sendBatch(batch, orient);
    gJoyActive = false;
    gAimState = AimState::Idle;
    gBufDx = gBufDy = 0.0f;
    gAimHandoffWaitUntil = {};
    gLmbStateMachine = LmbState::Idle;
    gRmbActive = false;
    for (auto& d : gDynSlots) d = {};
    if (gGyroAim.load()) gUdp.sendGyro(0, 0, 0);
}

void tickLoop() {
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    uint32_t tick = 0;
    uint32_t localProfVer = 0;
    Profile prof;
    auto nextWake = Clock::now();
    std::vector<UdpBridge::TouchCmd> batch;
    batch.reserve(12);

    while (gRunning.load(std::memory_order_relaxed)) {
        const uint32_t curVer = gProfileVersion.load(std::memory_order_acquire);
        if (curVer != localProfVer) {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            prof = gProfile;
            localProfVer = gProfileVersion.load(std::memory_order_relaxed);
        }
        const int intervalUs = 1000000 / std::clamp(prof.pollHz, 60, 250);
        nextWake += std::chrono::microseconds(intervalUs);
        auto now = Clock::now();
        if (nextWake < now - std::chrono::milliseconds(15)) nextWake = now;
        std::this_thread::sleep_until(nextWake);
        ++tick;
        now = Clock::now();

        if (gForceReleaseAll.exchange(false, std::memory_order_acq_rel)) {
            releaseAllSlots(prof.orientation);
            continue;
        }

        if (!gAimActive.load(std::memory_order_relaxed) ||
            gAltFreeCursor.load(std::memory_order_relaxed)) {
            if (gAimState != AimState::Idle || gJoyActive ||
                gLmbStateMachine != LmbState::Idle || gRmbActive) {
                releaseAllSlots(prof.orientation);
            }
            continue;
        }

        batch.clear();

        // -------- 1. Virtual Thumbstick (Slot 0: WASD + Shift Sprint) --------
        float ix = 0.0f, iy = 0.0f;
        if (gKeyState['W'].load(std::memory_order_relaxed)) iy -= 1.0f;
        if (gKeyState['S'].load(std::memory_order_relaxed)) iy += 1.0f;
        if (gKeyState['A'].load(std::memory_order_relaxed)) ix -= 1.0f;
        if (gKeyState['D'].load(std::memory_order_relaxed)) ix += 1.0f;
        const bool sprint = gKeyState[VK_LSHIFT].load(std::memory_order_relaxed) &&
                            gKeyState['W'].load(std::memory_order_relaxed) &&
                            !gKeyState['S'].load(std::memory_order_relaxed);

        if (ix != 0.0f || iy != 0.0f) {
            float len = std::sqrt(ix * ix + iy * iy);
            ix /= len;
            iy /= len;
            float tx = prof.joyX + ix * prof.joyRadius;
            float ty = sprint ? prof.joySprintY : (prof.joyY + iy * prof.joyRadius * 1.68f);
            if (!gJoyActive) {
                gJoyCurX = prof.joyX;
                gJoyCurY = prof.joyY;
                gJoyActive = true;
                queueSlotIfChanged(batch, 0, gJoyCurX, gJoyCurY, true, subtlePressure(tick));
            } else {
                // Smooth fast thumb slide; snaps cleanly once within 0.0008 so ZERO idle spam!
                float dxj = tx - gJoyCurX;
                float dyj = ty - gJoyCurY;
                if (std::fabs(dxj) < 0.0008f && std::fabs(dyj) < 0.0008f) {
                    gJoyCurX = tx;
                    gJoyCurY = ty;
                } else {
                    gJoyCurX += dxj * 0.55f;
                    gJoyCurY += dyj * 0.55f;
                }
                queueSlotIfChanged(batch, 0, gJoyCurX, gJoyCurY, true, subtlePressure(tick));
            }
        } else if (gJoyActive) {
            gJoyActive = false;
            queueSlotIfChanged(batch, 0, gJoyCurX, gJoyCurY, false, 0.0f);
        }

        // -------- 2 & 3. Unified Mouse-Aim (Slot 1) + LMB Fire-Drag Handoff (Slot 2) --------
        const float rawDx = static_cast<float>(gRawDx.exchange(0, std::memory_order_relaxed));
        const float rawDy = static_cast<float>(gRawDy.exchange(0, std::memory_order_relaxed));
        const float sens = gSensMul.load(std::memory_order_relaxed);
        const float yMul = prof.yRatio * gYRatioMul.load(std::memory_order_relaxed);
        const float stepX = rawDx * prof.mouseSensX * sens;
        const float stepY = rawDy * prof.mouseSensY * sens * yMul;

        if (gGyroAim.load(std::memory_order_relaxed)) {
            if (rawDx != 0.0f || rawDy != 0.0f) {
                gUdp.sendGyro(-rawDy * prof.gyroScale * sens * yMul,
                              -rawDx * prof.gyroScale * sens, 0.0f);
            } else {
                gUdp.sendGyro(0.0f, 0.0f, 0.0f);
            }
        }

        const bool lmbDown = gLmbState.load(std::memory_order_relaxed);
        const bool fireDrag = useFireDragHandoff(prof.fireMode, prof.lmbX);
        const bool fireOwnsAim = fireDrag && lmbDown;

        auto applyFireDragMove = [&](float dx, float dy) {
            if (dx == 0.0f && dy == 0.0f) return;
            float nx = gLmbCurX + dx;
            float ny = gLmbCurY + dy;
            bool outOfScreen = (nx < 0.24f || nx > 0.985f || ny < 0.05f || ny > 0.96f);
            if (outOfScreen) {
                // Clean 2-stage edge recenter on Slot 2 for infinite 360° aim while spraying
                gBufDx = std::clamp(dx, -0.08f, 0.08f);
                gBufDy = std::clamp(dy, -0.08f, 0.08f);
                queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, false, 0.0f);
                gLmbStateMachine = LmbState::RecenterWaitUp;
                gLmbTimer = now + std::chrono::milliseconds(6);
            } else {
                gLmbCurX = nx;
                gLmbCurY = ny;
                queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, true, subtlePressure(tick + 31));
            }
        };

        auto applyAimMove = [&](float dx, float dy) {
            if (dx == 0.0f && dy == 0.0f) return;
            gLastAimMoveTime = now;
            float nx = gAimCurX + dx;
            float ny = gAimCurY + dy;
            bool outOfBox = (std::fabs(nx - prof.aimX) > prof.aimBoxRadiusX) ||
                            (std::fabs(ny - prof.aimY) > prof.aimBoxRadiusY) ||
                            nx < 0.30f || nx > 0.88f || ny < 0.12f || ny > 0.80f;
            if (outOfBox) {
                gBufDx = std::clamp(dx, -0.08f, 0.08f);
                gBufDy = std::clamp(dy, -0.08f, 0.08f);
                queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, false, 0.0f);
                gAimState = AimState::RecenterWaitUp;
                gRecenterTimer = now + std::chrono::milliseconds(6);
            } else {
                gAimCurX = nx;
                gAimCurY = ny;
                queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, true, subtlePressure(tick + 17));
            }
        };

        if (fireOwnsAim) {
            // Free Fire Right-Fire Mode: cleanly lift Slot 1 so ONLY Slot 2 controls right-half aim + fire!
            if (gAimState != AimState::Idle || gSlotSent[1].down) {
                queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, false, 0.0f);
                gAimState = AimState::Idle;
            }
            const float fireStepX = stepX;
            const float fireStepY = (stepY < 0.0f) ? (stepY * (1.0f + prof.dragFireBoost)) : stepY;

            switch (gLmbStateMachine) {
                case LmbState::Idle:
                    gLmbCurX = prof.lmbX;
                    gLmbCurY = prof.lmbY;
                    queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, true, subtlePressure(tick + 31));
                    gBufDx = std::clamp(gBufDx + fireStepX, -0.08f, 0.08f);
                    gBufDy = std::clamp(gBufDy + fireStepY, -0.08f, 0.08f);
                    gLmbStateMachine = LmbState::DownSettle;
                    gLmbTimer = now + std::chrono::milliseconds(4);
                    break;

                case LmbState::DownSettle:
                    gBufDx = std::clamp(gBufDx + fireStepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + fireStepY, -0.10f, 0.10f);
                    if (now >= gLmbTimer) {
                        gLmbStateMachine = LmbState::Held;
                        float dx = gBufDx, dy = gBufDy;
                        gBufDx = gBufDy = 0.0f;
                        applyFireDragMove(dx, dy);
                    }
                    break;

                case LmbState::Held: {
                    float dx = fireStepX + gBufDx;
                    float dy = fireStepY + gBufDy;
                    gBufDx = gBufDy = 0.0f;
                    applyFireDragMove(dx, dy);
                    break;
                }

                case LmbState::RecenterWaitUp:
                    gBufDx = std::clamp(gBufDx + fireStepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + fireStepY, -0.10f, 0.10f);
                    if (now >= gLmbTimer) {
                        gLmbCurX = prof.lmbX;
                        gLmbCurY = prof.lmbY;
                        queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, true, subtlePressure(tick + 31));
                        gLmbStateMachine = LmbState::RecenterWaitDown;
                        gLmbTimer = now + std::chrono::milliseconds(4);
                    }
                    break;

                case LmbState::RecenterWaitDown:
                    gBufDx = std::clamp(gBufDx + fireStepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + fireStepY, -0.10f, 0.10f);
                    if (now >= gLmbTimer) {
                        gLmbStateMachine = LmbState::Held;
                        float dx = gBufDx, dy = gBufDy;
                        gBufDx = gBufDy = 0.0f;
                        applyFireDragMove(dx, dy);
                    }
                    break;
            }
        } else {
            // Release Slot 2 on LMB UP, or hold static Slot 2 in Separate Mode (Left Fire / BGMI)
            if (!lmbDown) {
                if (gLmbStateMachine != LmbState::Idle || gSlotSent[2].down) {
                    queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, false, 0.0f);
                    gLmbStateMachine = LmbState::Idle;
                    if (fireDrag) {
                        // 6ms settle so Unity commits Slot 2 TouchPhase.Ended BEFORE Slot 1 TouchPhase.Began
                        gAimHandoffWaitUntil = now + std::chrono::milliseconds(6);
                    }
                }
            } else {
                // Separate Mode (Left Fire button or BGMI): static fire press on Slot 2 (never fights Slot 1)
                if (gLmbStateMachine == LmbState::Idle) {
                    gLmbCurX = prof.lmbX;
                    gLmbCurY = prof.lmbY;
                    gLmbStateMachine = LmbState::Held;
                    queueSlotIfChanged(batch, 2, gLmbCurX, gLmbCurY, true, subtlePressure(tick + 31));
                }
            }

            // Smart Active-Anchor Aim (Slot 1): lands on movement, stays continuous while active,
            // lifts cleanly after 450ms stillness so Slot 1 never becomes stale after multi-key combos!
            switch (gAimState) {
                case AimState::Idle:
                    if (stepX != 0.0f || stepY != 0.0f || gBufDx != 0.0f || gBufDy != 0.0f) {
                        gBufDx = std::clamp(gBufDx + stepX, -0.10f, 0.10f);
                        gBufDy = std::clamp(gBufDy + stepY, -0.10f, 0.10f);
                        gLastAimMoveTime = now;
                        if (now >= gAimHandoffWaitUntil) {
                            gAimCurX = prof.aimX;
                            gAimCurY = prof.aimY;
                            queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, true, subtlePressure(tick + 11));
                            gAimState = AimState::DownSettle;
                            gRecenterTimer = now + std::chrono::milliseconds(4);
                        }
                    }
                    break;

                case AimState::DownSettle:
                    gBufDx = std::clamp(gBufDx + stepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + stepY, -0.10f, 0.10f);
                    if (stepX != 0.0f || stepY != 0.0f) gLastAimMoveTime = now;
                    if (now >= gRecenterTimer) {
                        gAimState = AimState::Anchored;
                        float dx = gBufDx, dy = gBufDy;
                        gBufDx = gBufDy = 0.0f;
                        applyAimMove(dx, dy);
                    }
                    break;

                case AimState::Anchored: {
                    float dx = stepX + gBufDx;
                    float dy = stepY + gBufDy;
                    gBufDx = gBufDy = 0.0f;
                    if (dx != 0.0f || dy != 0.0f) {
                        applyAimMove(dx, dy);
                    } else if (now - gLastAimMoveTime >= std::chrono::milliseconds(450)) {
                        // Clean idle lift so Slot 1 isn't a ghost finger during multi-key/UI actions
                        queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, false, 0.0f);
                        gAimState = AimState::Idle;
                    }
                    break;
                }

                case AimState::RecenterWaitUp:
                    gBufDx = std::clamp(gBufDx + stepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + stepY, -0.10f, 0.10f);
                    if (stepX != 0.0f || stepY != 0.0f) gLastAimMoveTime = now;
                    if (now >= gRecenterTimer) {
                        gAimCurX = prof.aimX;
                        gAimCurY = prof.aimY;
                        queueSlotIfChanged(batch, 1, gAimCurX, gAimCurY, true, subtlePressure(tick + 23));
                        gAimState = AimState::RecenterWaitDown;
                        gRecenterTimer = now + std::chrono::milliseconds(4);
                    }
                    break;

                case AimState::RecenterWaitDown:
                    gBufDx = std::clamp(gBufDx + stepX, -0.10f, 0.10f);
                    gBufDy = std::clamp(gBufDy + stepY, -0.10f, 0.10f);
                    if (stepX != 0.0f || stepY != 0.0f) gLastAimMoveTime = now;
                    if (now >= gRecenterTimer) {
                        gAimState = AimState::Anchored;
                        float dx = gBufDx, dy = gBufDy;
                        gBufDx = gBufDy = 0.0f;
                        applyAimMove(dx, dy);
                    }
                    break;
            }
        }

        // -------- 4. RMB Scope (Slot 3) --------
        const bool rmbDown = gRmbState.load(std::memory_order_relaxed);
        if (rmbDown != gRmbActive) {
            gRmbActive = rmbDown;
            queueSlotIfChanged(batch, 3, prof.rmbX, prof.rmbY, rmbDown, subtlePressure(tick + 37));
        }

        // -------- 5. Mouse Wheel Quick Weapon Taps --------
        int wd = gWheelDelta.exchange(0, std::memory_order_relaxed);
        if (wd != 0) {
            int targetVk = (wd > 0) ? prof.wheelUpVk : prof.wheelDownVk;
            for (const auto& b : prof.binds) {
                if (b.vk == targetVk) {
                    for (size_t i = 0; i < gDynSlots.size(); ++i) {
                        if (!gDynSlots[i].active) {
                            gDynSlots[i] = {targetVk, b.x, b.y, true,
                                            now + std::chrono::milliseconds(35), true};
                            queueSlotIfChanged(batch, static_cast<uint16_t>(4 + i),
                                               b.x, b.y, true, subtlePressure(tick + 41));
                            break;
                        }
                    }
                    break;
                }
            }
        }

        // -------- 6. Dynamic Keyboard & Side-Button Touches (Slots 4..9) --------
        // Release expired timed taps or released keys
        for (size_t i = 0; i < gDynSlots.size(); ++i) {
            auto& d = gDynSlots[i];
            if (!d.active) continue;
            bool shouldRelease = d.timedTap ? (now >= d.autoReleaseAt)
                                            : !gKeyState[d.vk].load(std::memory_order_relaxed);
            if (shouldRelease) {
                queueSlotIfChanged(batch, static_cast<uint16_t>(4 + i), d.x, d.y, false, 0.0f);
                d = {};
            }
        }
        // Activate newly pressed bound keys
        for (const auto& b : prof.binds) {
            if (b.vk <= 0 || b.vk >= 256) continue;
            if (!gKeyState[b.vk].load(std::memory_order_relaxed)) continue;
            bool already = false;
            for (const auto& d : gDynSlots) {
                if (d.active && d.vk == b.vk) { already = true; break; }
            }
            if (already) continue;
            for (size_t i = 0; i < gDynSlots.size(); ++i) {
                if (!gDynSlots[i].active) {
                    gDynSlots[i] = {b.vk, b.x, b.y, true, {}, false};
                    queueSlotIfChanged(batch, static_cast<uint16_t>(4 + i),
                                       b.x, b.y, true, subtlePressure(tick + 53 + static_cast<uint32_t>(i)));
                    break;
                }
            }
        }

        // -------- 7. Atomic Single-SYN_REPORT UDP Flush (ONLY if anything changed!) --------
        if (!batch.empty()) {
            gUdp.sendBatch(batch, prof.orientation);
        }
    }

    timeEndPeriod(1);
}

// ---------------- GDI+ Transparent Layered HUD Overlay & Drag-to-Edit ----------------

std::wstring toWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

void drawRoundedRect(Gdiplus::Graphics& g, Gdiplus::RectF r, float rad,
                     const Gdiplus::Brush* fill, const Gdiplus::Pen* stroke) {
    Gdiplus::GraphicsPath path;
    float d = rad * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180, 90);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    path.CloseFigure();
    if (fill) g.FillPath(fill, &path);
    if (stroke) g.DrawPath(stroke, &path);
}

void renderOverlay() {
    if (!gOverlayHwnd) return;
    int w = gOverlayScreenRect.right - gOverlayScreenRect.left;
    int h = gOverlayScreenRect.bottom - gOverlayScreenRect.top;
    if (w < 100 || h < 100) return;

    const int style = gOverlayStyle.load();
    const bool edit = gEditMode.load();
    const bool active = gAimActive.load();
    const bool altFree = gAltFreeCursor.load();

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    {
        Gdiplus::Graphics g(memDC);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        Profile prof;
        std::string toast;
        bool showToastNow = false;
        {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            prof = gProfile;
            if (!gToastText.empty() && Clock::now() < gToastUntil) {
                toast = gToastText;
                showToastNow = true;
            }
        }

        const BYTE alpha = edit ? 235 : (style == 2 ? 210 : (style == 1 ? 135 : 0));

        if (edit) {
            // Dim backdrop slightly in visual HUD edit mode
            Gdiplus::SolidBrush dim(Gdiplus::Color(70, 8, 12, 20));
            g.FillRectangle(&dim, 0, 0, w, h);
        }

        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::Font fontKey(&ff, 10.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
        Gdiplus::Font fontSub(&ff, 8.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
        Gdiplus::Font fontBar(&ff, 9.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
        Gdiplus::StringFormat sfCenter;
        sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
        sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        if (alpha > 0) {
            // 1. Joystick circle (WASD)
            float jx = prof.joyX * w;
            float jy = prof.joyY * h;
            float jr = prof.joyRadius * w;
            Gdiplus::SolidBrush jFill(Gdiplus::Color(alpha / 3, 14, 165, 233));
            Gdiplus::Pen jPen(Gdiplus::Color(alpha, 56, 189, 248), edit ? 2.2f : 1.5f);
            g.FillEllipse(&jFill, jx - jr, jy - jr, jr * 2, jr * 2);
            g.DrawEllipse(&jPen, jx - jr, jy - jr, jr * 2, jr * 2);
            Gdiplus::SolidBrush txtBr(Gdiplus::Color(alpha, 235, 245, 255));
            g.DrawString(L"WASD", -1, &fontKey, Gdiplus::RectF(jx - 32, jy - 12, 64, 24), &sfCenter, &txtBr);

            // 2. Aim Anchor & Box
            float ax = prof.aimX * w;
            float ay = prof.aimY * h;
            if (edit) {
                float bx = prof.aimBoxRadiusX * w;
                float by = prof.aimBoxRadiusY * h;
                Gdiplus::Pen boxPen(Gdiplus::Color(150, 16, 185, 129), 1.4f);
                boxPen.SetDashStyle(Gdiplus::DashStyleDash);
                g.DrawRectangle(&boxPen, ax - bx, ay - by, bx * 2, by * 2);
            }
            Gdiplus::SolidBrush aimFill(Gdiplus::Color(alpha / 2, 16, 185, 129));
            Gdiplus::Pen aimPen(Gdiplus::Color(alpha, 52, 211, 153), 1.8f);
            g.FillEllipse(&aimFill, ax - 18.0f, ay - 18.0f, 36.0f, 36.0f);
            g.DrawEllipse(&aimPen, ax - 18.0f, ay - 18.0f, 36.0f, 36.0f);
            g.DrawString(L"AIM", -1, &fontSub, Gdiplus::RectF(ax - 22.0f, ay - 10.0f, 44.0f, 20.0f), &sfCenter, &txtBr);

            // Helper to draw circular key badge (with selection glow + corner delete button in Edit Mode)
            gHasSelCloseRect = false;
            auto drawBadge = [&](float nx, float ny, const std::string& keyTxt,
                                 const std::string& lbl, Gdiplus::Color ring,
                                 bool selected = false, bool capturingThis = false) {
                float px = nx * w;
                float py = ny * h;
                float rad = 16.0f;
                if (edit && (selected || capturingThis)) {
                    Gdiplus::Color glowCol = capturingThis ? Gdiplus::Color(235, 250, 204, 21)
                                                           : Gdiplus::Color(220, 255, 255, 255);
                    Gdiplus::Pen glowPen(glowCol, 2.4f);
                    g.DrawEllipse(&glowPen, px - rad - 3.5f, py - rad - 3.5f,
                                  (rad + 3.5f) * 2, (rad + 3.5f) * 2);
                }
                Gdiplus::SolidBrush bg(Gdiplus::Color(static_cast<BYTE>(alpha * 0.78f), 11, 16, 26));
                Gdiplus::Pen pen(Gdiplus::Color(alpha, ring.GetR(), ring.GetG(), ring.GetB()),
                                 edit ? 2.0f : 1.4f);
                g.FillEllipse(&bg, px - rad, py - rad, rad * 2, rad * 2);
                g.DrawEllipse(&pen, px - rad, py - rad, rad * 2, rad * 2);
                std::string shortK = capturingThis ? "?" : shortKeyBadge(keyTxt);
                std::wstring wk = toWide(shortK);
                g.DrawString(wk.c_str(), -1, &fontKey, Gdiplus::RectF(px - 26, py - 12, 52, 24), &sfCenter, &txtBr);
                if (edit && !lbl.empty()) {
                    std::wstring wl = toWide(capturingThis ? "Press key..." : lbl);
                    Gdiplus::SolidBrush subBr(capturingThis ? Gdiplus::Color(245, 253, 224, 71)
                                                            : Gdiplus::Color(220, 186, 230, 253));
                    g.DrawString(wl.c_str(), -1, &fontSub, Gdiplus::RectF(px - 46, py + rad + 2, 92, 15), &sfCenter, &subBr);
                }
                if (edit && selected) {
                    float cx = px + rad - 1.0f;
                    float cy = py - rad + 1.0f;
                    float cr = 8.0f;
                    gSelCloseRect = Gdiplus::RectF(cx - cr - 2.0f, cy - cr - 2.0f, (cr + 2.0f) * 2, (cr + 2.0f) * 2);
                    gHasSelCloseRect = true;
                    Gdiplus::SolidBrush xFill(Gdiplus::Color(240, 220, 38, 38));
                    Gdiplus::Pen xPen(Gdiplus::Color(240, 255, 255, 255), 1.2f);
                    g.FillEllipse(&xFill, cx - cr, cy - cr, cr * 2, cr * 2);
                    g.DrawEllipse(&xPen, cx - cr, cy - cr, cr * 2, cr * 2);
                    g.DrawString(L"x", -1, &fontSub, Gdiplus::RectF(cx - cr, cy - cr - 1.0f, cr * 2, cr * 2), &sfCenter, &txtBr);
                }
            };

            const int capMode = gCaptureMode.load(std::memory_order_acquire);
            drawBadge(prof.lmbX, prof.lmbY, "LMB", "Fire", Gdiplus::Color(255, 244, 63, 94));
            drawBadge(prof.rmbX, prof.rmbY, "RMB", "Scope", Gdiplus::Color(255, 245, 158, 11));
            for (size_t i = 0; i < prof.binds.size(); ++i) {
                const auto& b = prof.binds[i];
                const bool isSel = edit && (static_cast<int>(i) == gSelectedBindIdx);
                const bool isCap = isSel && (capMode == static_cast<int>(CaptureMode::BindKey));
                Gdiplus::Color col = isCap ? Gdiplus::Color(255, 250, 204, 21)
                                           : (isSel ? Gdiplus::Color(255, 16, 185, 129)
                                                    : Gdiplus::Color(255, 56, 189, 248));
                drawBadge(b.x, b.y, b.keyName, b.label, col, isSel, isCap);
            }
        }

        // Top-center Edit Toolbar (in F8 Edit Mode) OR compact status pill (during play/toast)
        if (edit) {
            const int capMode = gCaptureMode.load(std::memory_order_acquire);
            const bool hasSel = (gSelectedBindIdx >= 0 &&
                                 gSelectedBindIdx < static_cast<int>(prof.binds.size()));
            const float gap = 8.0f;
            const float bh = 30.0f;
            const float wAdd = 114.0f;
            const float wLock = 154.0f;
            const float wRebind = 82.0f;
            const float wDel = 74.0f;
            const float wSave = 96.0f;
            const float totalW = wAdd + wLock + wRebind + wDel + wSave + gap * 4.0f;
            float x0 = std::max(8.0f, (w - totalW) * 0.5f);
            const float y0 = 8.0f;

            gBtnAddRect     = Gdiplus::RectF(x0, y0, wAdd, bh); x0 += wAdd + gap;
            gBtnLockKeyRect = Gdiplus::RectF(x0, y0, wLock, bh); x0 += wLock + gap;
            gBtnRebindRect  = Gdiplus::RectF(x0, y0, wRebind, bh); x0 += wRebind + gap;
            gBtnDeleteRect  = Gdiplus::RectF(x0, y0, wDel, bh); x0 += wDel + gap;
            gBtnSaveRect    = Gdiplus::RectF(x0, y0, wSave, bh);

            auto drawToolBtn = [&](const Gdiplus::RectF& r, const std::string& text,
                                   Gdiplus::Color fill, Gdiplus::Color bdr, Gdiplus::Color txtCol) {
                Gdiplus::SolidBrush fb(fill);
                Gdiplus::Pen bp(bdr, 1.4f);
                drawRoundedRect(g, r, 10.0f, &fb, &bp);
                Gdiplus::SolidBrush tb(txtCol);
                std::wstring wt = toWide(text);
                g.DrawString(wt.c_str(), -1, &fontBar, r, &sfCenter, &tb);
            };

            // 1. + Add Button
            drawToolBtn(gBtnAddRect, "+ Add Button",
                        Gdiplus::Color(225, 14, 116, 144),
                        Gdiplus::Color(245, 56, 189, 248),
                        Gdiplus::Color(250, 240, 249, 255));

            // 2. Lock Key: <key>
            const bool capToggle = (capMode == static_cast<int>(CaptureMode::ToggleKey));
            std::string lockLbl = capToggle
                ? "Press ANY key..."
                : ("Lock Key: " + shortKeyBadge(prof.aimToggleKey));
            drawToolBtn(gBtnLockKeyRect, lockLbl,
                        capToggle ? Gdiplus::Color(240, 180, 83, 9) : Gdiplus::Color(220, 30, 41, 59),
                        capToggle ? Gdiplus::Color(255, 253, 224, 71) : Gdiplus::Color(235, 245, 158, 11),
                        Gdiplus::Color(255, 254, 243, 199));

            // 3. Rebind selected button
            const bool capBind = (capMode == static_cast<int>(CaptureMode::BindKey));
            drawToolBtn(gBtnRebindRect, capBind ? "Press..." : "Rebind",
                        capBind ? Gdiplus::Color(235, 180, 83, 9)
                                : (hasSel ? Gdiplus::Color(220, 30, 41, 59) : Gdiplus::Color(150, 15, 23, 42)),
                        capBind ? Gdiplus::Color(255, 253, 224, 71)
                                : (hasSel ? Gdiplus::Color(220, 56, 189, 248) : Gdiplus::Color(110, 71, 85, 105)),
                        hasSel ? Gdiplus::Color(245, 224, 242, 254) : Gdiplus::Color(130, 148, 163, 184));

            // 4. Delete selected button
            drawToolBtn(gBtnDeleteRect, "Delete",
                        hasSel ? Gdiplus::Color(220, 127, 29, 29) : Gdiplus::Color(150, 15, 23, 42),
                        hasSel ? Gdiplus::Color(240, 248, 113, 113) : Gdiplus::Color(110, 71, 85, 105),
                        hasSel ? Gdiplus::Color(250, 254, 226, 226) : Gdiplus::Color(130, 148, 163, 184));

            // 5. Save & Exit (F8)
            drawToolBtn(gBtnSaveRect, "Save (F8)",
                        Gdiplus::Color(230, 6, 95, 70),
                        Gdiplus::Color(245, 52, 211, 153),
                        Gdiplus::Color(255, 236, 253, 245));

            // Slim hint / toast strip under toolbar
            std::string hint;
            if (capToggle) {
                hint = "PRESS ANY KEY (or MB4 / MB5 / MMB) FOR AIM LOCK KEY  |  Click Lock Key again to cancel";
            } else if (capBind) {
                hint = "PRESS ANY KEY (or MB4 / MB5 / MMB) FOR BUTTON  |  ESC to cancel";
            } else if (showToastNow) {
                hint = toast;
            } else {
                hint = "Drag buttons  |  Double-click empty area to Add  |  Double-click badge to Rebind  |  Right-click badge to Delete";
            }
            float hw = std::min(static_cast<float>(w) - 24.0f, 640.0f);
            float hx = (w - hw) * 0.5f;
            Gdiplus::RectF hr(hx, y0 + bh + 6.0f, hw, 22.0f);
            Gdiplus::SolidBrush hFill((capToggle || capBind) ? Gdiplus::Color(225, 120, 53, 15)
                                                             : Gdiplus::Color(195, 15, 23, 42));
            Gdiplus::Pen hPen((capToggle || capBind) ? Gdiplus::Color(245, 250, 204, 21)
                                                     : Gdiplus::Color(150, 56, 189, 248), 1.1f);
            drawRoundedRect(g, hr, 9.0f, &hFill, &hPen);
            Gdiplus::SolidBrush hTxt(Gdiplus::Color(245, 241, 245, 249));
            std::wstring wh = toWide(hint);
            g.DrawString(wh.c_str(), -1, &fontSub, hr, &sfCenter, &hTxt);
        } else if (alpha > 0 || showToastNow) {
            char bar[256];
            if (showToastNow) {
                std::snprintf(bar, sizeof(bar), "NEO RK.14 KEYMAPPER  |  %s", toast.c_str());
            } else {
                std::string tk = shortKeyBadge(prof.aimToggleKey);
                std::string st = active ? (altFree ? "FREE CURSOR (ALT)" : ("AIM ACTIVE (" + tk + ")"))
                                        : ("PAUSED (" + tk + " Lock)");
                std::snprintf(bar, sizeof(bar), "NEO RK.14 | %s | %s | Sens %.1fx | F8 Edit | F9 Mode",
                              st.c_str(), fireModeLabel(prof.fireMode, prof.lmbX), gSensMul.load());
            }
            float bw = std::min(static_cast<float>(w) - 24.0f, 580.0f);
            float bh = 28.0f;
            float bx = (w - bw) * 0.5f;
            float by = 8.0f;
            Gdiplus::Color pillCol = active ? Gdiplus::Color(195, 6, 78, 59)
                                            : Gdiplus::Color(185, 15, 23, 42);
            Gdiplus::Color bdrCol = active ? Gdiplus::Color(220, 16, 185, 129)
                                           : Gdiplus::Color(180, 56, 189, 248);
            Gdiplus::SolidBrush pFill(pillCol);
            Gdiplus::Pen pPen(bdrCol, 1.3f);
            drawRoundedRect(g, Gdiplus::RectF(bx, by, bw, bh), 14.0f, &pFill, &pPen);
            Gdiplus::SolidBrush pTxt(Gdiplus::Color(245, 241, 245, 249));
            std::wstring wb = toWide(bar);
            g.DrawString(wb.c_str(), -1, &fontBar, Gdiplus::RectF(bx, by, bw, bh), &sfCenter, &pTxt);
        }
    }

    POINT ptDst{gOverlayScreenRect.left, gOverlayScreenRect.top};
    SIZE szWnd{w, h};
    POINT ptSrc{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(gOverlayHwnd, screenDC, &ptDst, &szWnd, memDC, &ptSrc, 0, &bf, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

void syncOverlayToEmulator() {
    if (!gOverlayHwnd) return;
    HWND emu = gEmuHwnd;
    if (!emu || !IsWindow(emu) || !IsWindowVisible(emu)) {
        emu = findEmulatorWindow();
        gEmuHwnd = emu;
    }
    if (!emu || IsIconic(emu)) {
        if (IsWindowVisible(gOverlayHwnd)) ShowWindow(gOverlayHwnd, SW_HIDE);
        return;
    }

    // Auto-unlock aim cleanly if user Alt+Tabbed away from emulator
    if (gAimActive.load()) {
        HWND fg = GetForegroundWindow();
        if (fg != emu && fg != gOverlayHwnd) {
            char cls[64] = {};
            if (fg) GetClassNameA(fg, cls, sizeof(cls));
            std::string clsStr(cls);
            if (clsStr != "ConsoleWindowClass" && clsStr != "CASCADIA_HOSTING_WINDOW_CLASS") {
                setAimModeUIThread(false);
            }
        }
    }

    HWND vp = getEmulatorViewportWindow(emu);
    RECT rc{};
    if (!vp || !GetClientRect(vp, &rc)) return;
    POINT tl{rc.left, rc.top};
    POINT br{rc.right, rc.bottom};
    ClientToScreen(vp, &tl);
    ClientToScreen(vp, &br);
    RECT newRect{tl.x, tl.y, br.x, br.y};

    bool moved = (memcmp(&newRect, &gOverlayScreenRect, sizeof(RECT)) != 0);
    if (moved) {
        gOverlayScreenRect = newRect;
        gOverlayDirty.store(true, std::memory_order_release);
    }
    if (!IsWindowVisible(gOverlayHwnd)) {
        ShowWindow(gOverlayHwnd, SW_SHOWNOACTIVATE);
        gOverlayDirty.store(true, std::memory_order_release);
    }
    bool toastActive = false;
    {
        std::lock_guard<std::mutex> lk(gProfileMtx);
        if (!gToastText.empty() && Clock::now() >= gToastUntil) {
            gToastText.clear();
            gOverlayDirty.store(true, std::memory_order_release);
        } else if (!gToastText.empty()) {
            toastActive = true;
        }
    }
    (void)toastActive;

    if (gOverlayDirty.exchange(false, std::memory_order_acq_rel)) {
        publishKeymapperStatusProp();
        renderOverlay();
    }
}

void spawnCustomButtonUIThread(float nx, float ny) {
    cancelPendingCaptureUIThread(true);
    nx = std::clamp(nx, 0.05f, 0.95f);
    ny = std::clamp(ny, 0.14f, 0.92f);
    int newIdx = -1;
    {
        std::lock_guard<std::mutex> lk(gProfileMtx);
        KeyTouchBind kb;
        kb.vk = 0;
        kb.keyName = "?";
        kb.label = "Custom";
        kb.x = nx;
        kb.y = ny;
        gProfile.binds.push_back(kb);
        newIdx = static_cast<int>(gProfile.binds.size()) - 1;
    }
    gSelectedBindIdx = newIdx;
    gCaptureBindIsNew = true;
    gCaptureMode.store(static_cast<int>(CaptureMode::BindKey), std::memory_order_release);
    showToast("Press ANY key (or MB4/MB5/MMB) for new button — ESC to cancel", 4000);
    gOverlayDirty.store(true, std::memory_order_release);
    renderOverlay();
}

void deleteBindUIThread(int idx) {
    std::string removedName;
    {
        std::lock_guard<std::mutex> lk(gProfileMtx);
        if (idx < 0 || idx >= static_cast<int>(gProfile.binds.size())) return;
        removedName = shortKeyBadge(gProfile.binds[idx].keyName);
        gProfile.binds.erase(gProfile.binds.begin() + idx);
        rebuildMappedVkMaskLocked();
        saveProfileToFile(gProfile);
    }
    gCaptureMode.store(static_cast<int>(CaptureMode::None), std::memory_order_release);
    gCaptureBindIsNew = false;
    gSelectedBindIdx = -1;
    gDragKind = DragKind::None;
    gDragBindIdx = -1;
    gProfileVersion.fetch_add(1, std::memory_order_release);
    showToast("Deleted button [" + removedName + "]", 1600);
    gOverlayDirty.store(true, std::memory_order_release);
    renderOverlay();
}

void handleCapturedKeyUIThread(int vk) {
    if (vk <= 0 || vk >= 255) return;
    const int cap = gCaptureMode.load(std::memory_order_acquire);
    if (cap == static_cast<int>(CaptureMode::None)) return;

    // Disallow LMB/RMB (always reserved for UI / Fire / Scope) and F8 (Edit Mode toggle)
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_F8) {
        showToast("LMB / RMB / F8 are reserved — press another key", 1800);
        renderOverlay();
        return;
    }

    if (cap == static_cast<int>(CaptureMode::ToggleKey)) {
        std::string kname = vkToKeyName(vk);
        bool removedConflict = false;
        {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            gProfile.aimToggleVk = vk;
            gProfile.aimToggleKey = kname;
            // If an existing custom button used this same key, clear its mask priority cleanly
            for (const auto& b : gProfile.binds) {
                if (b.vk == vk) { removedConflict = true; break; }
            }
            rebuildMappedVkMaskLocked();
            saveProfileToFile(gProfile);
        }
        gCaptureMode.store(static_cast<int>(CaptureMode::None), std::memory_order_release);
        gProfileVersion.fetch_add(1, std::memory_order_release);
        std::string msg = "Aim Lock Key changed to [" + shortKeyBadge(kname) + "]";
        if (removedConflict) msg += " (overrides custom bind)";
        showToast(msg, 2200);
        gOverlayDirty.store(true, std::memory_order_release);
        renderOverlay();
        return;
    }

    if (cap == static_cast<int>(CaptureMode::BindKey)) {
        // ESC cancels custom button key capture
        if (vk == VK_ESCAPE) {
            cancelPendingCaptureUIThread(true);
            showToast("Cancelled key assignment", 1200);
            renderOverlay();
            return;
        }
        if (vk == 'W' || vk == 'A' || vk == 'S' || vk == 'D') {
            showToast("WASD is reserved for Joystick — press another key", 1800);
            renderOverlay();
            return;
        }
        const int toggleVk = gAimToggleVk.load(std::memory_order_acquire);
        if (vk == toggleVk) {
            showToast("[" + shortKeyBadge(vkToKeyName(vk)) + "] is your Aim Lock Key — change Lock Key first", 2200);
            renderOverlay();
            return;
        }
        std::string kname = vkToKeyName(vk);
        {
            std::lock_guard<std::mutex> lk(gProfileMtx);
            if (gSelectedBindIdx < 0 || gSelectedBindIdx >= static_cast<int>(gProfile.binds.size())) {
                gCaptureMode.store(static_cast<int>(CaptureMode::None), std::memory_order_release);
                gCaptureBindIsNew = false;
                return;
            }
            for (size_t i = 0; i < gProfile.binds.size(); ++i) {
                if (static_cast<int>(i) != gSelectedBindIdx && gProfile.binds[i].vk == vk) {
                    showToast("Key [" + shortKeyBadge(kname) + "] is already mapped — pick another or delete old one", 2200);
                    renderOverlay();
                    return;
                }
            }
            auto& b = gProfile.binds[gSelectedBindIdx];
            b.vk = vk;
            b.keyName = kname;
            if (b.label.empty() || b.label == "Custom" || b.label.rfind("Btn ", 0) == 0) {
                b.label = "Btn " + shortKeyBadge(kname);
            }
            rebuildMappedVkMaskLocked();
            saveProfileToFile(gProfile);
        }
        gCaptureMode.store(static_cast<int>(CaptureMode::None), std::memory_order_release);
        gCaptureBindIsNew = false;
        gProfileVersion.fetch_add(1, std::memory_order_release);
        showToast("Bound [" + shortKeyBadge(kname) + "] — drag onto game button!", 2000);
        gOverlayDirty.store(true, std::memory_order_release);
        renderOverlay();
    }
}

LRESULT CALLBACK overlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TIMER && wParam == 1) {
        syncOverlayToEmulator();
        return 0;
    }
    if (msg == kMsgCaptureKey) {
        if (gEditMode.load()) handleCapturedKeyUIThread(static_cast<int>(wParam));
        return 0;
    }
    if (msg == kMsgDeleteSelected) {
        if (gEditMode.load() && gSelectedBindIdx >= 0) deleteBindUIThread(gSelectedBindIdx);
        return 0;
    }
    if (gEditMode.load()) {
        int w = std::max(1, static_cast<int>(gOverlayScreenRect.right - gOverlayScreenRect.left));
        int h = std::max(1, static_cast<int>(gOverlayScreenRect.bottom - gOverlayScreenRect.top));
        float px = static_cast<float>(static_cast<short>(LOWORD(lParam)));
        float py = static_cast<float>(static_cast<short>(HIWORD(lParam)));
        float mx = px / static_cast<float>(w);
        float my = py / static_cast<float>(h);

        auto hitRect = [&](const Gdiplus::RectF& r) {
            return px >= r.X && px <= (r.X + r.Width) && py >= r.Y && py <= (r.Y + r.Height);
        };

        auto findBindAt = [&](float& outBestDist) -> int {
            int found = -1;
            outBestDist = 28.0f;
            std::lock_guard<std::mutex> lk(gProfileMtx);
            for (size_t i = 0; i < gProfile.binds.size(); ++i) {
                float dx = gProfile.binds[i].x * w - px;
                float dy = gProfile.binds[i].y * h - py;
                float d = std::sqrt(dx * dx + dy * dy);
                if (d < outBestDist) {
                    outBestDist = d;
                    found = static_cast<int>(i);
                }
            }
            return found;
        };

        if (msg == WM_RBUTTONDOWN) {
            cancelPendingCaptureUIThread(true);
            if (py <= 70.0f) return 0;
            float bd = 0.0f;
            int hitIdx = findBindAt(bd);
            if (hitIdx >= 0) {
                deleteBindUIThread(hitIdx);
            } else {
                spawnCustomButtonUIThread(mx, my);
            }
            return 0;
        }

        if (msg == WM_LBUTTONDBLCLK) {
            if (py <= 70.0f) return 0;
            float bd = 0.0f;
            int hitIdx = findBindAt(bd);
            if (hitIdx >= 0) {
                cancelPendingCaptureUIThread(true);
                gSelectedBindIdx = hitIdx;
                gCaptureBindIsNew = false;
                gCaptureMode.store(static_cast<int>(CaptureMode::BindKey), std::memory_order_release);
                showToast("Press ANY key (or MB4/MB5/MMB) to rebind button — ESC to cancel", 3500);
                renderOverlay();
            } else {
                spawnCustomButtonUIThread(mx, my);
            }
            return 0;
        }

        if (msg == WM_LBUTTONDOWN) {
            // 1. Check Edit Mode toolbar buttons first
            if (hitRect(gBtnAddRect)) {
                float off = static_cast<float>((gCustomSpawnSeq++ % 6) - 2) * 0.045f;
                spawnCustomButtonUIThread(0.50f + off, 0.50f + (off * 0.5f));
                return 0;
            }
            if (hitRect(gBtnLockKeyRect)) {
                if (gCaptureMode.load(std::memory_order_acquire) == static_cast<int>(CaptureMode::ToggleKey)) {
                    cancelPendingCaptureUIThread(false);
                    showToast("Lock Key unchanged", 1200);
                } else {
                    cancelPendingCaptureUIThread(true);
                    gCaptureMode.store(static_cast<int>(CaptureMode::ToggleKey), std::memory_order_release);
                    showToast("Press ANY key (including ESC, ~, CAPS, MB4/MB5) for Aim Lock Key", 4500);
                }
                renderOverlay();
                return 0;
            }
            if (hitRect(gBtnRebindRect)) {
                if (gSelectedBindIdx >= 0) {
                    if (gCaptureMode.load(std::memory_order_acquire) == static_cast<int>(CaptureMode::BindKey)) {
                        cancelPendingCaptureUIThread(true);
                    } else {
                        gCaptureBindIsNew = false;
                        gCaptureMode.store(static_cast<int>(CaptureMode::BindKey), std::memory_order_release);
                        showToast("Press ANY key (or MB4/MB5/MMB) to rebind — ESC to cancel", 3500);
                    }
                    renderOverlay();
                } else {
                    showToast("Click a custom button first to rebind its key", 1600);
                    renderOverlay();
                }
                return 0;
            }
            if (hitRect(gBtnDeleteRect)) {
                if (gSelectedBindIdx >= 0) {
                    deleteBindUIThread(gSelectedBindIdx);
                } else {
                    showToast("Click a custom button first to delete it", 1600);
                    renderOverlay();
                }
                return 0;
            }
            if (hitRect(gBtnSaveRect)) {
                setEditModeUIThread(false);
                return 0;
            }
            // 2. Check red 'x' delete badge on currently selected custom button
            if (gHasSelCloseRect && gSelectedBindIdx >= 0 && hitRect(gSelCloseRect)) {
                deleteBindUIThread(gSelectedBindIdx);
                return 0;
            }

            // Clicking outside toolbar cancels pending ToggleKey capture cleanly
            if (gCaptureMode.load(std::memory_order_acquire) == static_cast<int>(CaptureMode::ToggleKey)) {
                cancelPendingCaptureUIThread(false);
            }

            SetCapture(hwnd);
            {
                std::lock_guard<std::mutex> lk(gProfileMtx);
                auto dist = [&](float x, float y) {
                    float dx = (x - mx) * w;
                    float dy = (y - my) * h;
                    return std::sqrt(dx * dx + dy * dy);
                };
                float bestD = 32.0f;
                gDragKind = DragKind::None;
                gDragBindIdx = -1;
                if (dist(gProfile.joyX, gProfile.joyY) < std::max(45.0f, gProfile.joyRadius * w)) {
                    gDragKind = DragKind::Joy;
                    bestD = dist(gProfile.joyX, gProfile.joyY);
                }
                if (dist(gProfile.aimX, gProfile.aimY) < bestD) {
                    gDragKind = DragKind::Aim;
                    bestD = dist(gProfile.aimX, gProfile.aimY);
                }
                if (dist(gProfile.lmbX, gProfile.lmbY) < bestD) {
                    gDragKind = DragKind::Lmb;
                    bestD = dist(gProfile.lmbX, gProfile.lmbY);
                }
                if (dist(gProfile.rmbX, gProfile.rmbY) < bestD) {
                    gDragKind = DragKind::Rmb;
                    bestD = dist(gProfile.rmbX, gProfile.rmbY);
                }
                for (size_t i = 0; i < gProfile.binds.size(); ++i) {
                    float d = dist(gProfile.binds[i].x, gProfile.binds[i].y);
                    if (d < bestD) {
                        bestD = d;
                        gDragKind = DragKind::Bind;
                        gDragBindIdx = static_cast<int>(i);
                    }
                }
            }
            if (gDragKind == DragKind::Bind) {
                if (gSelectedBindIdx != gDragBindIdx &&
                    gCaptureMode.load(std::memory_order_acquire) == static_cast<int>(CaptureMode::BindKey)) {
                    int prevSel = gSelectedBindIdx;
                    size_t beforeCount = 0;
                    { std::lock_guard<std::mutex> lk(gProfileMtx); beforeCount = gProfile.binds.size(); }
                    cancelPendingCaptureUIThread(true);
                    size_t afterCount = 0;
                    { std::lock_guard<std::mutex> lk(gProfileMtx); afterCount = gProfile.binds.size(); }
                    if (afterCount < beforeCount && prevSel >= 0 && prevSel < gDragBindIdx) {
                        gDragBindIdx--;
                    }
                }
                gSelectedBindIdx = gDragBindIdx;
            } else {
                if (gCaptureMode.load(std::memory_order_acquire) == static_cast<int>(CaptureMode::BindKey)) {
                    cancelPendingCaptureUIThread(true);
                }
                gSelectedBindIdx = -1;
            }
            gOverlayDirty.store(true, std::memory_order_release);
            renderOverlay();
            return 0;
        }
        if (msg == WM_MOUSEMOVE && gDragKind != DragKind::None) {
            mx = std::clamp(mx, 0.02f, 0.98f);
            my = std::clamp(my, 0.04f, 0.96f);
            {
                std::lock_guard<std::mutex> lk(gProfileMtx);
                switch (gDragKind) {
                    case DragKind::Joy: gProfile.joyX = mx; gProfile.joyY = my; break;
                    case DragKind::Aim: gProfile.aimX = mx; gProfile.aimY = my; break;
                    case DragKind::Lmb: gProfile.lmbX = mx; gProfile.lmbY = my; break;
                    case DragKind::Rmb: gProfile.rmbX = mx; gProfile.rmbY = my; break;
                    case DragKind::Bind:
                        if (gDragBindIdx >= 0 && gDragBindIdx < static_cast<int>(gProfile.binds.size())) {
                            gProfile.binds[gDragBindIdx].x = mx;
                            gProfile.binds[gDragBindIdx].y = my;
                        }
                        break;
                    default: break;
                }
            }
            gProfileVersion.fetch_add(1, std::memory_order_release);
            gOverlayDirty.store(true, std::memory_order_release);
            renderOverlay();
            return 0;
        }
        if (msg == WM_LBUTTONUP && gDragKind != DragKind::None) {
            ReleaseCapture();
            gDragKind = DragKind::None;
            gDragBindIdx = -1;
            return 0;
        }
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        gRunning.store(false);
        ClipCursor(nullptr);
        if (gMsgHwnd) PostMessageA(gMsgHwnd, WM_QUIT, 0, 0);
        return TRUE;
    }
    return FALSE;
}

void printBanner() {
    std::cout << "====================================================================\n";
    std::cout << "  NEO RK.14 Keymapper v2.2 (Custom Buttons + Rebindable Aim Lock)\n";
    std::cout << "  UDP Multi-Touch Bridge -> 127.0.0.1:" << kDefaultPort << " (Atomic SYN_REPORT)\n";
    std::cout << "====================================================================\n\n";
    std::cout << "  Hotkeys:\n";
    std::cout << "    " << gProfile.aimToggleKey << " (or F1)       : Toggle Shooting / Aim Mode (changeable in F8 Edit Mode)\n";
    std::cout << "    Hold Left Alt     : Temporary Free Cursor (loot / map)\n";
    std::cout << "    F2 / F3           : Switch Profile (Free Fire MAX / BGMI)\n";
    std::cout << "    F4                : Toggle 500Hz Hybrid Gyro Aim\n";
    std::cout << "    F5                : Hot-Reload Profile JSON\n";
    std::cout << "    F6                : Cycle Orientation (Native 0 / Land 90 / Land 270)\n";
    std::cout << "    F7                : Cycle HUD Overlay (Subtle / Bright / Hidden)\n";
    std::cout << "    F8                : Visual HUD Edit (Add/Delete/Rebind Buttons + Change Lock Key)\n";
    std::cout << "    F9                : Cycle Fire-Aim Mode (Auto / FireDrag / Separate)\n";
    std::cout << "    [ / ]             : Decrease / Increase Overall Sensitivity\n";
    std::cout << "    Shift+[ / Shift+] : Adjust Y-Axis Drag-Headshot Ratio\n";
    std::cout << "    Mouse Wheel       : Quick Swap Weapon 1 / Weapon 2\n";
    std::cout << "    Ctrl+C            : Exit Cleanly\n\n";
    std::cout << "  Active Profile: " << gProfile.name << " (" << gProfile.pollHz << " Hz, "
              << gProfile.binds.size() << " binds, LockKey: " << gProfile.aimToggleKey
              << ", FireMode: " << fireModeLabel(gProfile.fireMode, gProfile.lmbX) << ")\n";
    std::cout << "  Transparent HUD overlay attaches automatically to NEO RK.14 window.\n" << std::flush;
}

}  // namespace

int main(int argc, char** argv) {
    uint16_t port = kDefaultPort;
    std::string exeDir = ".";
    if (argc > 0 && argv[0]) {
        std::string p(argv[0]);
        size_t sl = p.find_last_of("\\/");
        if (sl != std::string::npos) exeDir = p.substr(0, sl);
    }

    // Default to Free Fire MAX first (F2=Free Fire MAX, F3=BGMI)
    gProfilePaths = {
        exeDir + "\\profiles\\freefiremax.json",
        exeDir + "\\profiles\\bgmi.json",
    };
    if (argc > 1 && argv[1][0] != '-') {
        gProfilePaths.insert(gProfilePaths.begin(), argv[1]);
    }

    for (size_t i = 0; i < gProfilePaths.size(); ++i) {
        if (loadProfileFromFile(gProfilePaths[i], gProfile)) {
            gActiveProfileIdx = static_cast<int>(i);
            break;
        }
    }
    rebuildMappedVkMaskLocked();

    if (!gUdp.init(port)) {
        std::cerr << "[ERROR] Failed to initialize Winsock2 UDP bridge.\n";
        return 1;
    }

    // Automated loopback verification (--test-udp / --test-multi)
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--test-udp") {
            std::cout << "[TEST] Sending atomic multi-touch swipe burst to 127.0.0.1:" << port << "...\n";
            gUdp.sendTouch(1, 0.62f, 0.41f, true, gProfile.orientation, false, 512.0f);
            for (int step = 1; step <= 10; ++step) {
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                gUdp.sendTouch(1, 0.62f + step * 0.015f, 0.41f - step * 0.005f,
                               true, gProfile.orientation, false, 512.0f);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            gUdp.sendTouch(1, 0.77f, 0.36f, false, gProfile.orientation);
            std::cout << "[TEST] Complete (" << gUdp.packetsSent() << " UDP FastInput packets sent).\n";
            gUdp.shutdown();
            return 0;
        }
        if (std::string(argv[i]) == "--test-multi") {
            std::cout << "[TEST-MULTI] Running real v2.1 tickLoop: WASD+Shift+Space+C+RMB+LMB FireDrag handoff...\n";
            gAimActive.store(true);
            std::thread worker(tickLoop);
            // Phase 1: Move WASD+Shift + Aim sweep on Slot 1 (pre-fire)
            gKeyState['W'].store(true);
            gKeyState['D'].store(true);
            gKeyState[VK_LSHIFT].store(true);
            for (int k = 0; k < 8; ++k) {
                gRawDx.fetch_add(18);
                gRawDy.fetch_add(-6);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
            // Phase 2: Press Jump (Space) + Crouch (C) + Scope (RMB) + Fire (LMB) + aim left/right/up/down!
            gKeyState[VK_SPACE].store(true);
            gKeyState['C'].store(true);
            gRmbState.store(true);
            gLmbState.store(true);
            for (int k = 0; k < 12; ++k) {
                gRawDx.fetch_add(k < 6 ? 25 : -30);
                gRawDy.fetch_add(k < 6 ? -10 : 8);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
            // Phase 3: Release LMB + keys, keep moving mouse -> verifies clean Slot 2 -> Slot 1 handoff!
            gLmbState.store(false);
            gKeyState[VK_SPACE].store(false);
            gKeyState['C'].store(false);
            gRmbState.store(false);
            for (int k = 0; k < 8; ++k) {
                gRawDx.fetch_add(-20);
                gRawDy.fetch_add(-5);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
            // Release all cleanly
            gKeyState['W'].store(false);
            gKeyState['D'].store(false);
            gKeyState[VK_LSHIFT].store(false);
            gAimActive.store(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(24));
            gRunning.store(false);
            worker.join();
            releaseAllSlots(gProfile.orientation);
            std::cout << "[TEST-MULTI] Complete (" << gUdp.packetsSent() << " UDP packets sent).\n";
            gUdp.shutdown();
            return 0;
        }
        if (std::string(argv[i]) == "--test-custom-binds") {
            std::cout << "[TEST-CUSTOM] Verifying VK<->Name mapping, configurable aim_toggle_key, and custom button round-trip...\n";
            const int testVks[] = {
                VK_ESCAPE, VK_OEM_3, VK_CAPITAL, VK_LCONTROL, VK_LMENU, VK_TAB,
                VK_F1, VK_F12, VK_XBUTTON1, VK_XBUTTON2, VK_MBUTTON,
                VK_OEM_5, VK_OEM_MINUS, VK_NUMPAD5, 'V', 'X', '5'
            };
            for (int vk : testVks) {
                std::string name = vkToKeyName(vk);
                int back = keyNameToVK(name);
                if (back != vk) {
                    std::cerr << "[FAIL] VK round-trip mismatch: vk=" << vk
                              << " name=" << name << " back=" << back << "\n";
                    gUdp.shutdown();
                    return 2;
                }
            }
            if (gProfile.aimToggleVk != VK_ESCAPE) {
                std::cerr << "[FAIL] Default aimToggleVk expected VK_ESCAPE (27), got "
                          << gProfile.aimToggleVk << "\n";
                gUdp.shutdown();
                return 3;
            }
            char tmpPath[MAX_PATH] = {};
            GetTempPathA(MAX_PATH, tmpPath);
            std::string testJson = std::string(tmpPath) + "os1_km_roundtrip_test.json";
            Profile p = gProfile;
            p.filePath = testJson;
            p.aimToggleVk = VK_CAPITAL;
            p.aimToggleKey = vkToKeyName(VK_CAPITAL);
            p.binds.push_back({'V', "V", "Btn V", 0.42f, 0.63f});
            p.binds.push_back({VK_MBUTTON, "MBUTTON", "Btn MMB", 0.58f, 0.72f});
            p.binds.push_back({VK_OEM_5, "BSLASH", "Btn \\", 0.31f, 0.44f});
            if (!saveProfileToFile(p)) {
                std::cerr << "[FAIL] saveProfileToFile failed\n";
                gUdp.shutdown();
                return 4;
            }
            Profile loaded;
            bool ok = loadProfileFromFile(testJson, loaded);
            DeleteFileA(testJson.c_str());
            if (!ok || loaded.aimToggleVk != VK_CAPITAL || loaded.aimToggleKey != "CAPS" ||
                loaded.binds.size() != p.binds.size() ||
                loaded.binds[loaded.binds.size() - 3].vk != 'V' ||
                loaded.binds[loaded.binds.size() - 2].vk != VK_MBUTTON ||
                loaded.binds[loaded.binds.size() - 1].vk != VK_OEM_5) {
                std::cerr << "[FAIL] Profile JSON round-trip failed (aimToggleKey="
                          << loaded.aimToggleKey << ", binds=" << loaded.binds.size() << ")\n";
                gUdp.shutdown();
                return 5;
            }
            // Verify custom binds actually drive tickLoop touch slots cleanly!
            {
                std::lock_guard<std::mutex> lk(gProfileMtx);
                gProfile = loaded;
                rebuildMappedVkMaskLocked();
            }
            if (gAimToggleVk.load() != VK_CAPITAL ||
                !gMappedVkMask['V'].load() ||
                !gMappedVkMask[VK_MBUTTON].load() ||
                !gMappedVkMask[VK_OEM_5].load() ||
                gMappedVkMask[VK_CAPITAL].load()) {
                std::cerr << "[FAIL] Mapped VK mask check failed!\n";
                gUdp.shutdown();
                return 6;
            }
            gProfileVersion.fetch_add(1, std::memory_order_release);
            gAimActive.store(true);
            std::thread worker(tickLoop);
            gKeyState['V'].store(true);
            gKeyState[VK_MBUTTON].store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            gKeyState['V'].store(false);
            gKeyState[VK_MBUTTON].store(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            gAimActive.store(false);
            gRunning.store(false);
            worker.join();
            releaseAllSlots(gProfile.orientation);
            std::cout << "[TEST-CUSTOM] ALL CHECKS PASSED (" << gUdp.packetsSent() << " UDP touch packets sent).\n";
            gUdp.shutdown();
            return 0;
        }
    }

    // Detect silent background mode (launched directly from OS-1 Emulator sidebar)
    bool silentMode = false;
    for (int i = 1; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--silent" || a == "--background") {
            silentMode = true;
        }
    }

    // Single-instance guard so clicking rapidly never spawns duplicate hooks
    HANDLE hSingleMutex = CreateMutexW(nullptr, TRUE, L"Local\\OS1KeymapperV2Singleton");
    if (hSingleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hSingleMutex);
        gUdp.shutdown();
        return 0;
    }
    if (silentMode) {
        FreeConsole();
    }

    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    // Initialize GDI+ for smooth per-pixel alpha HUD overlay
    ULONG_PTR gdiToken = 0;
    Gdiplus::GdiplusStartupInput gdiIn;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiIn, nullptr);

    HINSTANCE hInst = GetModuleHandleA(nullptr);

    // 1. Message-only window for 1000Hz lock-free Raw Input mouse capture
    WNDCLASSA wcRaw{};
    wcRaw.lpfnWndProc = rawInputWndProc;
    wcRaw.hInstance = hInst;
    wcRaw.lpszClassName = "OS1KeymapperV2Raw";
    RegisterClassA(&wcRaw);
    gMsgHwnd = CreateWindowExA(0, wcRaw.lpszClassName, "", 0, 0, 0, 0, 0,
                               HWND_MESSAGE, nullptr, hInst, nullptr);

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = gMsgHwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        std::cerr << "[ERROR] RegisterRawInputDevices failed.\n";
        return 1;
    }

    // 2. Transparent Click-Through Layered HUD Overlay window
    WNDCLASSA wcOv{};
    wcOv.style = CS_DBLCLKS;
    wcOv.lpfnWndProc = overlayWndProc;
    wcOv.hInstance = hInst;
    wcOv.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcOv.lpszClassName = "OS1KeymapperV2Overlay";
    RegisterClassA(&wcOv);
    gOverlayHwnd = CreateWindowExA(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wcOv.lpszClassName, "OS1 HUD Overlay", WS_POPUP,
        0, 0, 400, 300, nullptr, nullptr, hInst, nullptr);
    SetTimer(gOverlayHwnd, 1, 33, nullptr);  // 30Hz emulator window tracking

    gKbdHook = SetWindowsHookExA(WH_KEYBOARD_LL, lowLevelKeyboardProc, nullptr, 0);
    gMouseHook = SetWindowsHookExA(WH_MOUSE_LL, lowLevelMouseProc, nullptr, 0);
    if (!gKbdHook || !gMouseHook) {
        std::cerr << "[ERROR] Failed to install low-level hooks.\n";
        return 1;
    }

    if (!silentMode) {
        printBanner();
    }
    publishKeymapperStatusProp();
    std::thread worker(tickLoop);

    MSG msg{};
    while (gRunning.load() && GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    setAimModeUIThread(false);
    gRunning.store(false);
    if (worker.joinable()) worker.join();
    releaseAllSlots(gProfile.orientation);
    if (gKbdHook) UnhookWindowsHookEx(gKbdHook);
    if (gMouseHook) UnhookWindowsHookEx(gMouseHook);
    if (gOverlayHwnd) { KillTimer(gOverlayHwnd, 1); DestroyWindow(gOverlayHwnd); }
    if (gMsgHwnd) {
        RemovePropA(gMsgHwnd, "OS1_KM_FLAGS");
        DestroyWindow(gMsgHwnd);
    }
    if (hSingleMutex) {
        ReleaseMutex(hSingleMutex);
        CloseHandle(hSingleMutex);
    }
    Gdiplus::GdiplusShutdown(gdiToken);
    gUdp.shutdown();
    return 0;
}
