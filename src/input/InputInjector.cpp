#include "input/InputInjector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace od {

namespace {

constexpr double kPixelsPerWheelNotch = 100.0; // heuristic; not specified by the wire protocol
constexpr UINT32 kPenPointerId = 1;
constexpr double kMaxPenPressure = 1024.0; // POINTER_PEN_INFO.pressure range
constexpr double kRadToDeg = 57.295779513082320876798; // 180/pi
constexpr ULONG kMaxTouchContacts = 10;
constexpr LONG kTouchContactHalfPx = 10; // default finger contact area (protocol has no size)
constexpr UINT32 kMaxTouchPressure = 1024;

// ---- fork-private keyboard channel (opendisplay-ohos) ----
// The wire carries CGEventFlags-style bits so both forks share one format.
constexpr int64_t kFlagShift = 1 << 17;   // NSEventModifierFlagShift
constexpr int64_t kFlagControl = 1 << 18; // NSEventModifierFlagControl
constexpr int64_t kFlagAlt = 1 << 19;     // NSEventModifierFlagOption
constexpr int64_t kFlagCmd = 1 << 20;     // NSEventModifierFlagCommand
constexpr unsigned kModShift = 1u << 0;
constexpr unsigned kModCtrl = 1u << 1;
constexpr unsigned kModAlt = 1u << 2;
constexpr unsigned kModWin = 1u << 3;
constexpr WORD kModVks[4] = { VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN };

void InjectKey(WORD vk, bool down, bool extended)
{
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &input, sizeof(INPUT));
}

unsigned ModifierBitOf(WORD vk)
{
    switch (vk) {
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return kModShift;
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return kModCtrl;
        case VK_MENU: case VK_LMENU: case VK_RMENU: return kModAlt;
        case VK_LWIN: case VK_RWIN: return kModWin;
        default: return 0;
    }
}

// Keys whose injected form needs the extended-key flag to reach the right
// key (without it, arrows/home/ins read as their numpad counterparts).
bool IsExtendedVk(WORD vk)
{
    switch (vk) {
        case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
        case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_INSERT: case VK_DELETE:
        case VK_LWIN: case VK_RWIN: case VK_APPS:
            return true;
        default:
            return vk >= VK_F13 && vk <= VK_F24;
    }
}

// UIKit's spherical pen angles -> the tilt pair Windows wants (degrees,
// -90..90), using the W3C Pointer Events conversion. The macOS injector's
// formula is deliberately *not* reused: CGEvent tilt fields are normalized
// to -1..1, POINTER_PEN_INFO is in degrees.
void DeriveTilt(double azimuth, double altitude, INT32& tiltX, INT32& tiltY)
{
    double sinAlt = std::sin(altitude);
    double cosAlt = std::cos(altitude);
    double x = std::atan2(cosAlt * std::cos(azimuth), sinAlt) * kRadToDeg;
    double y = std::atan2(cosAlt * std::sin(azimuth), sinAlt) * kRadToDeg;
    tiltX = static_cast<INT32>(std::lround(std::clamp(x, -90.0, 90.0)));
    tiltY = static_cast<INT32>(std::lround(std::clamp(y, -90.0, 90.0)));
}

void SendMouseInput(DWORD flags, LONG dx = 0, LONG dy = 0, LONG mouseData = 0)
{
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = dx;
    input.mi.dy = dy;
    input.mi.mouseData = mouseData;
    input.mi.dwFlags = flags;
    SendInput(1, &input, sizeof(INPUT));
}

void FillTouchInfo(POINTER_TYPE_INFO& info, UINT32 pointerId, POINT pt, UINT32 pointerFlags)
{
    info = {};
    info.type = PT_TOUCH;
    info.touchInfo.pointerInfo.pointerType = PT_TOUCH;
    info.touchInfo.pointerInfo.pointerId = pointerId;
    info.touchInfo.pointerInfo.ptPixelLocation = pt;
    info.touchInfo.pointerInfo.pointerFlags = pointerFlags;
    info.touchInfo.touchFlags = TOUCH_FLAG_NONE;
    // Protocol has no contact size; a small default area keeps apps that read
    // rcContact happy and matches typical finger injection samples.
    info.touchInfo.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
    info.touchInfo.rcContact.left = pt.x - kTouchContactHalfPx;
    info.touchInfo.rcContact.top = pt.y - kTouchContactHalfPx;
    info.touchInfo.rcContact.right = pt.x + kTouchContactHalfPx;
    info.touchInfo.rcContact.bottom = pt.y + kTouchContactHalfPx;
    info.touchInfo.pressure = kMaxTouchPressure;
}

} // namespace

bool InputInjector::EnsureTouchDevice()
{
    if (touchDevice_ != nullptr)
        return true;
    if (touchDeviceFailed_)
        return false;

    touchDevice_ = CreateSyntheticPointerDevice(PT_TOUCH, kMaxTouchContacts, POINTER_FEEDBACK_DEFAULT);
    if (touchDevice_ == nullptr) {
        fprintf(stderr, "CreateSyntheticPointerDevice(PT_TOUCH) failed: %lu\n", GetLastError());
        touchDeviceFailed_ = true;
        return false;
    }
    return true;
}

void InputInjector::FlushTouches(UINT32 focusId, UINT32 focusPhaseFlag)
{
    if (touches_.empty())
        return;

    std::vector<POINTER_TYPE_INFO> infos;
    infos.reserve(touches_.size());

    for (const auto& entry : touches_) {
        const UINT32 id = entry.first;
        const TouchContact& c = entry.second;
        UINT32 flags;
        if (id == focusId) {
            if (focusPhaseFlag & POINTER_FLAG_UP) {
                // UP or UP|CANCELED: leave interactive state (no INCONTACT).
                flags = POINTER_FLAG_INRANGE | focusPhaseFlag;
            } else if (focusPhaseFlag & POINTER_FLAG_DOWN) {
                flags = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN;
            } else {
                flags = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
            }
        } else {
            // Sibling contacts stay in contact for the same frame.
            flags = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
        }

        POINTER_TYPE_INFO info{};
        FillTouchInfo(info, id, c.pt, flags);
        infos.push_back(info);
    }

    if (!InjectSyntheticPointerInput(touchDevice_, infos.data(), static_cast<UINT32>(infos.size())) &&
        !touchInjectFailed_) {
        touchInjectFailed_ = true;
        fprintf(stderr, "InjectSyntheticPointerInput(PT_TOUCH) failed: %lu (n=%zu, focus=%u flags=0x%08X)\n",
                GetLastError(), infos.size(), focusId, focusPhaseFlag);
    }
}

void InputInjector::ReleaseAllTouches()
{
    if (touchDevice_ == nullptr || touches_.empty()) {
        touches_.clear();
        return;
    }

    // Lift every contact with UP in one frame (siblings as UP too).
    std::vector<POINTER_TYPE_INFO> infos;
    infos.reserve(touches_.size());
    for (const auto& entry : touches_) {
        POINTER_TYPE_INFO info{};
        FillTouchInfo(info, entry.first, entry.second.pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UP);
        infos.push_back(info);
    }
    InjectSyntheticPointerInput(touchDevice_, infos.data(), static_cast<UINT32>(infos.size()));
    touches_.clear();
}

void InputInjector::HandleTouch(const TouchMsg& touch)
{
    if (!EnsureTouchDevice())
        return;

    const POINT pt = ScreenPoint(touch.x, touch.y);
    const UINT32 id = touch.id;

    switch (touch.phase) {
        case TouchPhase::Began:
            touches_[id] = TouchContact{pt, true};
            FlushTouches(id, POINTER_FLAG_DOWN);
            break;
        case TouchPhase::Moved:
            if (auto it = touches_.find(id); it == touches_.end() || !it->second.down) {
                // Missed began (or reconnect mid-drag): synthesize a down.
                touches_[id] = TouchContact{pt, true};
                FlushTouches(id, POINTER_FLAG_DOWN);
            } else {
                it->second.pt = pt;
                FlushTouches(id, POINTER_FLAG_UPDATE);
            }
            break;
        case TouchPhase::Ended:
        case TouchPhase::Cancelled: {
            auto it = touches_.find(id);
            if (it == touches_.end())
                break;
            it->second.pt = pt;
            const UINT32 upFlags = (touch.phase == TouchPhase::Cancelled)
                                       ? (POINTER_FLAG_UP | POINTER_FLAG_CANCELED)
                                       : POINTER_FLAG_UP;
            FlushTouches(id, upFlags);
            touches_.erase(it);
            break;
        }
        default:
            break;
    }
}

void InputInjector::HandleScroll(const ScrollMsg& scroll)
{
    if (scroll.dy != 0.0) {
        LONG delta = static_cast<LONG>((scroll.dy / kPixelsPerWheelNotch) * WHEEL_DELTA);
        if (delta != 0)
            SendMouseInput(MOUSEEVENTF_WHEEL, 0, 0, delta);
    }
    if (scroll.dx != 0.0) {
        LONG delta = static_cast<LONG>((scroll.dx / kPixelsPerWheelNotch) * WHEEL_DELTA);
        if (delta != 0)
            SendMouseInput(MOUSEEVENTF_HWHEEL, 0, 0, delta);
    }
}

bool InputInjector::MouseAbsSpace(double nx, double ny, LONG& vx, LONG& vy) const
{
    // monitorRect_ is desktop-global (GetMonitorInfo rcMonitor), so a point may
    // land past the monitor's edge (nx outside [0,1]) on an adjacent physical
    // display — same roaming semantics as the macOS injector's screenPoint.
    const double x = monitorRect_.left + nx * (monitorRect_.right - monitorRect_.left);
    const double y = monitorRect_.top + ny * (monitorRect_.bottom - monitorRect_.top);
    const LONG vsX = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONG vsY = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const LONG vsW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const LONG vsH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vsW <= 1 || vsH <= 1)
        return false;
    vx = static_cast<LONG>(std::lround((x - vsX) * 65535.0 / (vsW - 1)));
    vy = static_cast<LONG>(std::lround((y - vsY) * 65535.0 / (vsH - 1)));
    return true;
}

void InputInjector::HandleMouse(const MouseMsg& mouse)
{
    LONG vx = 0, vy = 0;
    if (!MouseAbsSpace(mouse.x, mouse.y, vx, vy))
        return;

    const bool right = mouse.button == 1;
    const DWORD move = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    switch (mouse.phase) {
        case MousePhase::Down:
            SendMouseInput(move | (right ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN), vx, vy);
            if (right) mouseRightDown_ = true; else mouseLeftDown_ = true;
            break;
        case MousePhase::Up:
            SendMouseInput(move | (right ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP), vx, vy);
            if (right) mouseRightDown_ = false; else mouseLeftDown_ = false;
            break;
        case MousePhase::Move:
            // Windows derives drag from the injected button state; no drag flag.
            SendMouseInput(move, vx, vy);
            break;
        default:
            break;
    }
}

void InputInjector::HandleKey(const KeyMsg& key)
{
    // 1) Sync held modifiers to the flags bitmask. The receiver sends its own
    //    modifier state with every event, so diffing keeps our injected state
    //    matching what the remote keyboard reports (down arrives with its flag
    //    set, up arrives with it cleared).
    unsigned desired = 0;
    if (key.flags & kFlagShift) desired |= kModShift;
    if (key.flags & kFlagControl) desired |= kModCtrl;
    if (key.flags & kFlagAlt) desired |= kModAlt;
    if (key.flags & kFlagCmd) desired |= kModWin;
    for (int i = 0; i < 4; ++i) {
        const bool want = (desired >> i) & 1u;
        const bool have = (injectedMods_ >> i) & 1u;
        if (want != have) {
            InjectKey(kModVks[i], want, IsExtendedVk(kModVks[i]));
            if (want) {
                injectedMods_ |= 1u << i;
            } else {
                injectedMods_ &= ~(1u << i);
            }
        }
    }

    // 2) Main key. A modifier key event is already covered by the sync above
    //    — injecting it again would double-stroke it.
    const WORD vk = static_cast<WORD>(key.code);
    if (const unsigned bit = ModifierBitOf(vk); bit != 0 && (desired & bit) != 0)
        return;
    InjectKey(vk, key.down, IsExtendedVk(vk));
}

InputInjector::~InputInjector()
{
    if (touchDevice_ != nullptr)
        DestroySyntheticPointerDevice(touchDevice_);
    if (penDevice_ != nullptr)
        DestroySyntheticPointerDevice(penDevice_);
}

POINT InputInjector::ScreenPoint(double nx, double ny) const
{
    // Pen/touch injection takes physical pixels relative to the *top-left of the
    // virtual screen*, not SendInput's 0..65535 space and not raw desktop
    // coordinates: MonitorRect() is GetMonitorInfo's rcMonitor, so a monitor
    // left of or above the primary is negative there, and Windows drops such
    // frames without an error (InjectSyntheticPointerInput still returns TRUE).
    // A touch on the padding strip still lands on the desktop's edge.
    nx = (std::min)(nx / contentFx_.load(), 1.0);
    ny = (std::min)(ny / contentFy_.load(), 1.0);
    POINT pt;
    pt.x = monitorRect_.left + std::lround(nx * (monitorRect_.right - monitorRect_.left)) -
           GetSystemMetrics(SM_XVIRTUALSCREEN);
    pt.y = monitorRect_.top + std::lround(ny * (monitorRect_.bottom - monitorRect_.top)) -
           GetSystemMetrics(SM_YVIRTUALSCREEN);
    return pt;
}

bool InputInjector::EnsurePenDevice()
{
    if (penDevice_ != nullptr)
        return true;
    if (penDeviceFailed_)
        return false;

    penDevice_ = CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
    if (penDevice_ == nullptr) {
        // Pre-1809 Windows, or the slot is taken. Give up for this session
        // rather than hammering the API once per pen sample; finger touch is
        // unaffected and the pen still moves the cursor as plain touch.
        fprintf(stderr, "CreateSyntheticPointerDevice(PT_PEN) failed: %lu\n", GetLastError());
        penDeviceFailed_ = true;
        return false;
    }
    return true;
}

void InputInjector::InjectPen(UINT32 flags, POINT pt, double pressure, double azimuth, double altitude)
{
    lastPenPoint_ = pt;

    POINTER_TYPE_INFO info{};
    info.type = PT_PEN;
    info.penInfo.pointerInfo.pointerType = PT_PEN;
    info.penInfo.pointerInfo.pointerId = kPenPointerId;
    info.penInfo.pointerInfo.ptPixelLocation = pt;
    info.penInfo.pointerInfo.pointerFlags = flags;
    info.penInfo.penFlags = PEN_FLAG_NONE;
    info.penInfo.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
    info.penInfo.pressure =
        static_cast<UINT32>(std::lround(std::clamp(pressure, 0.0, 1.0) * kMaxPenPressure));
    DeriveTilt(azimuth, altitude, info.penInfo.tiltX, info.penInfo.tiltY);

    if (!InjectSyntheticPointerInput(penDevice_, &info, 1) && !injectFailed_) {
        injectFailed_ = true; // one line, not one per sample
        fprintf(stderr, "InjectSyntheticPointerInput failed: %lu (flags=0x%08X, pt=%ld,%ld)\n",
                GetLastError(), flags, pt.x, pt.y);
    }
}

void InputInjector::ReleasePenIfDown(POINT pt)
{
    if (!penDown_)
        return;
    InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_UP, pt, 0.0, 0.0, kPencilAltitudeUpright);
    penDown_ = false;
}

void InputInjector::HandlePencil(const PencilMsg& pencil)
{
    if (!EnsurePenDevice())
        return;

    const POINT pt = ScreenPoint(pencil.x, pencil.y);

    switch (pencil.phase) {
        case PencilPhase::Down:
            InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN, pt,
                      pencil.pressure, pencil.azimuth, pencil.altitude);
            penDown_ = true;
            penInRange_ = true;
            break;
        case PencilPhase::Move:
            if (penDown_) {
                InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE, pt,
                          pencil.pressure, pencil.azimuth, pencil.altitude);
            } else {
                InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0.0, pencil.azimuth,
                          pencil.altitude);
            }
            penInRange_ = true;
            break;
        case PencilPhase::Up:
            ReleasePenIfDown(pt);
            break;
        case PencilPhase::Hover:
            // A stroke that ran off the panel edge comes back as hover while we
            // still hold the pen down - release it first, or the button stays
            // stuck (same recovery as the macOS injector).
            ReleasePenIfDown(pt);
            InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0.0, pencil.azimuth,
                      pencil.altitude);
            penInRange_ = true;
            break;
        default:
            break;
    }
}

void InputInjector::EndSession()
{
    ReleaseAllTouches();

    // Fork-private channel cleanup: a link that dies mid-keystroke must not
    // leave a forwarded button or modifier stuck on the PC.
    if (mouseLeftDown_) {
        SendMouseInput(MOUSEEVENTF_LEFTUP);
        mouseLeftDown_ = false;
    }
    if (mouseRightDown_) {
        SendMouseInput(MOUSEEVENTF_RIGHTUP);
        mouseRightDown_ = false;
    }
    for (int i = 0; i < 4; ++i) {
        if ((injectedMods_ >> i) & 1u) {
            InjectKey(kModVks[i], false, IsExtendedVk(kModVks[i]));
        }
    }
    injectedMods_ = 0;

    if (penDevice_ == nullptr)
        return;

    ReleasePenIfDown(lastPenPoint_);
    if (penInRange_) {
        // No INRANGE flag: tells Windows the pen left hover range for good.
        InjectPen(POINTER_FLAG_UPDATE, lastPenPoint_, 0.0, 0.0, kPencilAltitudeUpright);
        penInRange_ = false;
    }
}

void InputInjector::HandleProximity(const ProximityMsg& proximity)
{
    if (!EnsurePenDevice())
        return;
    if (proximity.entering == penInRange_)
        return;

    const POINT pt = ScreenPoint(proximity.x, proximity.y);

    if (proximity.entering) {
        InjectPen(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0.0, 0.0, kPencilAltitudeUpright);
    } else {
        ReleasePenIfDown(pt);
        // No INRANGE: that is what tells Windows the pen left hover range.
        InjectPen(POINTER_FLAG_UPDATE, pt, 0.0, 0.0, kPencilAltitudeUpright);
    }
    penInRange_ = proximity.entering;
}

} // namespace od
