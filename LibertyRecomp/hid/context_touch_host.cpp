#include "context_touch_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/input/absolute_pointer.h>
#include <rex/input/pointer_clock.h>
#include <rex/platform.h>

#include "input/context_touch_controls.h"
#include "input/context_touch_settings.h"

#if !REX_PLATFORM_CONSOLE
#include <SDL3/SDL.h>
#include <rex/input/sdl/physical_device_inventory.h>
#include <rex/input/sdl/pointer_clock.h>
#elif REX_PLATFORM_NX
#include <switch.h>
#endif

namespace TouchHost {
#if REX_PLATFORM_NX
void UpdateSwitchWindow(bool focused, int& width, int& height);
#endif
namespace {

std::mutex geometry_mutex;
float logical_width = 0.0f;
float logical_height = 0.0f;
float safe_x = 0.0f;
float safe_y = 0.0f;
float safe_width = 0.0f;
float safe_height = 0.0f;
rex::ui::GuestOutputTransform presentation;

void PublishGeometryLocked(uint64_t timestamp) {
  auto& service = rex::input::GetAbsolutePointerService();
  service.SetLogicalSize(logical_width, logical_height, timestamp);
  if (!presentation.IsValid() || logical_width <= 0.0f || logical_height <= 0.0f) {
    service.UpdatePresentation({}, 0, 0, 0, 0, timestamp);
    return;
  }
  const float scale_x = float(presentation.surface_width) / logical_width;
  const float scale_y = float(presentation.surface_height) / logical_height;
  service.UpdatePresentation(presentation, int32_t(std::lround(safe_x * scale_x)),
      int32_t(std::lround(safe_y * scale_y)), int32_t(std::lround(safe_width * scale_x)),
      int32_t(std::lround(safe_height * scale_y)), timestamp);
}

#if !REX_PLATFORM_CONSOLE
SDL_Window* sdl_window = nullptr;
std::mutex event_mutex;
SDL_WindowID attached_window_id = 0;  // Protected by event_mutex.
int pixel_width = 0, pixel_height = 0;  // Main thread only.

enum class EventKind { kTouch, kPhysical, kGeometry, kFocusLost, kFocusGained };
struct PendingEvent {
  EventKind kind;
  SDL_TouchFingerEvent finger{};
  uint64_t timestamp;
};
std::deque<PendingEvent> pending_events;
bool pending_touch_history_lost = false;
rex::input::sdl::PhysicalDeviceInventory sdl_device_inventory;

void RefreshSDLGeometry(uint64_t timestamp) {
  pixel_width = pixel_height = 0;
  int width = 0, height = 0, pixels_x = 0, pixels_y = 0;
  if (sdl_window) {
    SDL_GetWindowSize(sdl_window, &width, &height);
    SDL_GetWindowSizeInPixels(sdl_window, &pixels_x, &pixels_y);
  }
  if (width <= 0 || height <= 0 || pixels_x <= 0 || pixels_y <= 0) {
    std::lock_guard lock(geometry_mutex);
    logical_width = logical_height = 0;
    PublishGeometryLocked(timestamp);
    return;
  }
  pixel_width = pixels_x;
  pixel_height = pixels_y;
  SDL_Rect safe{0, 0, width, height};
  SDL_Rect reported_safe{};
  if (SDL_GetWindowSafeArea(sdl_window, &reported_safe) &&
      reported_safe.w > 0 && reported_safe.h > 0)
    safe = reported_safe;
  std::lock_guard lock(geometry_mutex);
  logical_width = float(width);
  logical_height = float(height);
  safe_x = float(safe.x);
  safe_y = float(safe.y);
  safe_width = float(safe.w);
  safe_height = float(safe.h);
  if (presentation.surface_width != uint32_t(pixels_x) ||
      presentation.surface_height != uint32_t(pixels_y)) {
    // The renderer replaces the provisional full-window transform with the
    // exact final output rectangle before submission of the next frame.
    presentation = {0, uint32_t(pixels_x), uint32_t(pixels_y), uint32_t(pixels_x),
        uint32_t(pixels_y), 0, 0, uint32_t(pixels_x), uint32_t(pixels_y),
        uint32_t(pixels_x), uint32_t(pixels_y)};
  }
  PublishGeometryLocked(timestamp);
}
#elif REX_PLATFORM_NX
struct Contact { float x = 0.0f; float y = 0.0f; };
std::unordered_map<uint32_t, Contact> switch_contacts;
uint64_t last_sampling_number = 0;
AppletOperationMode last_operation_mode = AppletOperationMode_Handheld;
bool switch_focused = false;
bool switch_initialized = false;
bool switch_wait_for_release = false;
bool switch_usb_initialized = false;
uint64_t next_switch_inventory_ns = 0;

void RefreshSwitchDeviceInventory(uint64_t timestamp, bool force) {
  if (!force && timestamp < next_switch_inventory_ns) return;
  next_switch_inventory_ns = timestamp + 1000000000;
  auto& service = rex::input::GetAbsolutePointerService();
  HidMouseState mouse{};
  if (hidGetMouseStates(&mouse, 1) > 0)
    service.ReplacePhysicalMice((mouse.attributes & HidMouseAttribute_IsConnected) ?
        std::vector<uint64_t>{1} : std::vector<uint64_t>{}, timestamp);

  constexpr std::array ids{HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3,
      HidNpadIdType_No4, HidNpadIdType_No5, HidNpadIdType_No6, HidNpadIdType_No7,
      HidNpadIdType_No8, HidNpadIdType_Handheld};
  std::vector<uint64_t> controllers;
  for (const auto id : ids) {
    const uint32_t styles = hidGetNpadStyleSet(id);
    const auto connected = [id](auto read, bool require_joycon = false) {
      HidNpadCommonState state{};
      if (read(id, &state, 1) == 0 || !(state.attributes & HidNpadAttribute_IsConnected))
        return false;
      // A handheld logical slot alone is not proof that either Joy-Con exists.
      return !require_joycon || (state.attributes &
          (HidNpadAttribute_IsLeftConnected | HidNpadAttribute_IsRightConnected)) != 0;
    };
    if (((styles & HidNpadStyleTag_NpadFullKey) && connected(hidGetNpadStatesFullKey)) ||
        ((styles & HidNpadStyleTag_NpadHandheld) && connected(hidGetNpadStatesHandheld, true)) ||
        ((styles & HidNpadStyleTag_NpadJoyDual) && connected(hidGetNpadStatesJoyDual, true)) ||
        ((styles & HidNpadStyleTag_NpadJoyLeft) && connected(hidGetNpadStatesJoyLeft)) ||
        ((styles & HidNpadStyleTag_NpadJoyRight) && connected(hidGetNpadStatesJoyRight)))
      controllers.push_back(uint64_t(id) + 1);
  }
  service.ReplaceGameControllers(controllers, timestamp);

  if (switch_usb_initialized) {
    UsbHsInterfaceFilter filter{};
    filter.Flags = UsbHsInterfaceFilterFlags_bInterfaceClass |
        UsbHsInterfaceFilterFlags_bInterfaceSubClass | UsbHsInterfaceFilterFlags_bInterfaceProtocol;
    filter.bInterfaceClass = USB_CLASS_HID;
    filter.bInterfaceSubClass = 1;  // USB HID boot interface.
    filter.bInterfaceProtocol = 1;  // Keyboard boot protocol.
    std::array<UsbHsInterface, 16> interfaces{};
    s32 count = 0;
    // This query reads descriptors from usb:hs; it never acquires interfaces,
    // submits USB transfers, or waits for an attached device to respond.
    if (R_SUCCEEDED(usbHsQueryAllInterfaces(&filter, interfaces.data(), sizeof(interfaces), &count)))
      service.ReplacePhysicalKeyboards(count > 0 ? std::vector<uint64_t>{1} :
          std::vector<uint64_t>{}, timestamp);
  }
}
#endif

}  // namespace

void Initialize(const std::filesystem::path& settings_path) {
  gta4::input::ConfigureContextTouchSettings(settings_path);
  gta4::input::InitializeContextTouchControls();
#if REX_PLATFORM_NX
  hidInitializeTouchScreen();
  hidInitializeMouse();
  // An absent service can leave SM GetService waiting for registration. Use
  // usb:hs only when another host component or the loader already provides it.
  if (serviceIsActive(usbHsGetServiceSession()) ||
      smGetServiceOverride(smEncodeName("usb:hs")) != INVALID_HANDLE)
    switch_usb_initialized = R_SUCCEEDED(usbHsInitialize());
  switch_initialized = true;
  last_operation_mode = appletGetOperationMode();
#endif
}

void Cancel() {
  rex::input::GetAbsolutePointerService().SetFocused(false, rex::input::PointerMonotonicNanoseconds());
}

void Shutdown() {
  Cancel();
  gta4::input::ShutdownContextTouchControls();
  gta4::input::FlushContextTouchSettings();
#if REX_PLATFORM_NX
  if (switch_usb_initialized) usbHsExit();
  switch_usb_initialized = false;
  switch_initialized = false;
  switch_contacts.clear();
#endif
}

void UpdatePresentation(uint32_t width, uint32_t height,
                        uint32_t output_width, uint32_t output_height) {
  std::lock_guard lock(geometry_mutex);
  presentation = {0, width, height, width, height,
      (int32_t(width) - int32_t(output_width)) / 2,
      (int32_t(height) - int32_t(output_height)) / 2,
      output_width, output_height, output_width, output_height};
  PublishGeometryLocked(rex::input::PointerMonotonicNanoseconds());
}

void AttachSDLWindow(SDL_Window* window) {
#if !REX_PLATFORM_CONSOLE
  sdl_window = window;
  {
    std::lock_guard lock(event_mutex);
    attached_window_id = window ? SDL_GetWindowID(window) : 0;
    pending_events.clear();
    pending_touch_history_lost = false;
  }
  const uint64_t timestamp = rex::input::PointerMonotonicNanoseconds();
  rex::input::GetAbsolutePointerService().CancelAll(timestamp);
  RefreshSDLGeometry(timestamp);
  if (window) sdl_device_inventory.Refresh(timestamp, true);
  rex::input::GetAbsolutePointerService().SetFocused(
      window && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS), timestamp);
#else
  (void)window;
#endif
}

void OnSDLEvent(const SDL_Event& event) {
#if !REX_PLATFORM_CONSOLE
  EventKind kind;
  SDL_WindowID id = 0;
  switch (event.type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
      id = event.tfinger.windowID;
      if (!id && event.type != SDL_EVENT_FINGER_CANCELED) return;
      kind = EventKind::kTouch;
      break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
      if (!event.key.windowID || !event.key.which) return;
      id = event.key.windowID;
      kind = EventKind::kPhysical;
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (!event.button.windowID || !rex::input::sdl::IsPhysicalMouseId(event.button.which)) return;
      id = event.button.windowID;
      kind = EventKind::kPhysical;
      break;
    case SDL_EVENT_MOUSE_MOTION:
      if (!event.motion.windowID || !rex::input::sdl::IsPhysicalMouseId(event.motion.which) ||
          (event.motion.xrel == 0 && event.motion.yrel == 0)) return;
      id = event.motion.windowID;
      kind = EventKind::kPhysical;
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      if (!event.wheel.windowID || !rex::input::sdl::IsPhysicalMouseId(event.wheel.which)) return;
      id = event.wheel.windowID;
      kind = EventKind::kPhysical;
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      if (std::abs(int(event.gaxis.value)) <= 8192) return;
      [[fallthrough]];
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      kind = EventKind::kPhysical;
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
      id = event.window.windowID;
      [[fallthrough]];
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
    case SDL_EVENT_TERMINATING:
      kind = EventKind::kFocusLost;
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      id = event.window.windowID;
      [[fallthrough]];
    case SDL_EVENT_DID_ENTER_FOREGROUND:
      kind = EventKind::kFocusGained;
      break;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
      id = event.window.windowID;
      kind = EventKind::kGeometry;
      break;
    case SDL_EVENT_KEYBOARD_ADDED:
    case SDL_EVENT_KEYBOARD_REMOVED:
    case SDL_EVENT_MOUSE_ADDED:
    case SDL_EVENT_MOUSE_REMOVED:
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED:
      sdl_device_inventory.MarkDirty();
      return;
    default:
      return;
  }

  std::lock_guard lock(event_mutex);
  if (!attached_window_id || (id && id != attached_window_id)) return;
  const auto timestamp = rex::input::sdl::PointerEventTimestamp(event.common.timestamp);
  if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
      event.type == SDL_EVENT_DID_ENTER_BACKGROUND || event.type == SDL_EVENT_TERMINATING)
    rex::input::GetAbsolutePointerService().SetSuspended(true, timestamp);
  else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND)
    rex::input::GetAbsolutePointerService().SetSuspended(false, timestamp);

  PendingEvent next{.kind = kind, .timestamp = timestamp};
  if (kind == EventKind::kTouch) next.finger = event.tfinger;
  if (kind != EventKind::kTouch && !pending_events.empty() && pending_events.back().kind == kind) {
    pending_events.back() = next;
    return;
  }
  if (pending_events.size() == rex::input::AbsolutePointerService::kMaxQueuedEvents) {
    // A gap can hide a reversal or a release. Only the latest focus state and
    // a geometry refresh survive this prefix. Later fresh Downs are usable.
    bool have_focus = false, have_geometry = false;
    std::deque<PendingEvent> retained;
    for (auto it = pending_events.rbegin(); it != pending_events.rend(); ++it) {
      if (it->kind == EventKind::kGeometry && !have_geometry) {
        retained.push_front(*it);
        have_geometry = true;
      } else if ((it->kind == EventKind::kFocusLost || it->kind == EventKind::kFocusGained) && !have_focus) {
        retained.push_front(*it);
        have_focus = true;
      }
    }
    pending_events.swap(retained);
    pending_touch_history_lost = true;
  }
  pending_events.push_back(next);
#else
  (void)event;
#endif
}

void PumpSDLEvents() {
#if !REX_PLATFORM_CONSOLE
  std::deque<PendingEvent> events;
  bool history_lost = false;
  {
    std::lock_guard lock(event_mutex);
    events.swap(pending_events);
    history_lost = pending_touch_history_lost;
    pending_touch_history_lost = false;
  }
  if (!sdl_window) return;
  auto& service = rex::input::GetAbsolutePointerService();
  if (history_lost) service.CancelAll(events.front().timestamp);
  sdl_device_inventory.Refresh(rex::input::PointerMonotonicNanoseconds());
  for (const auto& event : events) {
    switch (event.kind) {
      case EventKind::kTouch: {
        const auto& finger = event.finger;
        if (pixel_width <= 0 || pixel_height <= 0 ||
            (finger.type != SDL_EVENT_FINGER_CANCELED &&
             SDL_GetTouchDeviceType(finger.touchID) != SDL_TOUCH_DEVICE_DIRECT)) break;
        using Phase = rex::input::AbsolutePointerPhase;
        const auto phase = finger.type == SDL_EVENT_FINGER_DOWN ? Phase::kDown :
            finger.type == SDL_EVENT_FINGER_MOTION ? Phase::kMove :
            finger.type == SDL_EVENT_FINGER_UP ? Phase::kUp : Phase::kCancel;
        service.SubmitPointer(finger.touchID, finger.fingerID, phase, finger.x * pixel_width,
                              finger.y * pixel_height, finger.pressure, event.timestamp);
        break;
      }
      case EventKind::kPhysical:
        service.NotifyPhysicalInput(event.timestamp);
        break;
      case EventKind::kFocusLost:
        service.SetFocused(false, event.timestamp);
        break;
      case EventKind::kFocusGained:
        RefreshSDLGeometry(event.timestamp);
        sdl_device_inventory.Refresh(event.timestamp, true);
        service.SetFocused((SDL_GetWindowFlags(sdl_window) & SDL_WINDOW_INPUT_FOCUS) != 0,
                           event.timestamp);
        break;
      case EventKind::kGeometry:
        service.CancelAll(event.timestamp);
        RefreshSDLGeometry(event.timestamp);
        break;
    }
  }
#endif
}

void PumpSwitch() {
#if REX_PLATFORM_NX
  if (!switch_initialized) return;
  const uint64_t timestamp = rex::input::PointerMonotonicNanoseconds();
  auto& service = rex::input::GetAbsolutePointerService();
  const auto mode = appletGetOperationMode();
  const bool focused = appletGetFocusState() == AppletFocusState_InFocus &&
                       mode == AppletOperationMode_Handheld;
  RefreshSwitchDeviceInventory(timestamp, focused != switch_focused || mode != last_operation_mode);
  if (focused != switch_focused || mode != last_operation_mode) {
    service.CancelAll(timestamp);
    switch_contacts.clear();
    switch_wait_for_release = true;
    switch_focused = focused;
    last_operation_mode = mode;
  }
  int window_width = 0, window_height = 0;
  UpdateSwitchWindow(appletGetFocusState() == AppletFocusState_InFocus, window_width, window_height);
  {
    std::lock_guard lock(geometry_mutex);
    logical_width = float(window_width);
    logical_height = float(window_height);
    safe_x = safe_y = 0.0f;
    safe_width = logical_width;
    safe_height = logical_height;
    PublishGeometryLocked(timestamp);
  }
  service.SetFocused(focused, timestamp);
  // libnx returns newest first. Consume the whole fresh history in temporal
  // order so a tap between applet-loop iterations still has Down and Up.
  std::array<HidTouchScreenState, 17> states{};
  const int count = hidGetTouchScreenStates(states.data(), int(states.size()));
  for (int index = count; index > 0;) {
    const auto& state = states[--index];
    if (state.sampling_number <= last_sampling_number) continue;
    if (last_sampling_number != 0 && state.sampling_number > last_sampling_number + 1) {
      // An overrun can hide a release/reuse of finger_id. Existing owners must
      // be cancelled and a fresh physical contact required after the gap.
      service.CancelAll(timestamp);
      switch_contacts.clear();
      switch_wait_for_release = true;
    }
    last_sampling_number = state.sampling_number;
    if (!focused) continue;
    if (switch_wait_for_release) {
      if (state.count == 0) switch_wait_for_release = false;
      continue;
    }
    std::unordered_map<uint32_t, Contact> next;
    for (int contact_index = 0;
         contact_index < state.count && contact_index < int(std::size(state.touches));
         ++contact_index) {
      const auto& touch = state.touches[contact_index];
      const Contact point{float(touch.x), float(touch.y)};
      const bool start = (touch.attributes & HidTouchAttribute_Start) != 0;
      const bool end = (touch.attributes & HidTouchAttribute_End) != 0;
      if (start && switch_contacts.contains(touch.finger_id)) {
        service.SubmitPointer(1, touch.finger_id, rex::input::AbsolutePointerPhase::kCancel,
            point.x, point.y, 0.0f, timestamp);
        switch_contacts.erase(touch.finger_id);
      }
      if (end) {
        if (start)
          service.SubmitPointer(1, touch.finger_id, rex::input::AbsolutePointerPhase::kDown,
              point.x, point.y, 1.0f, timestamp);
        service.SubmitPointer(1, touch.finger_id, rex::input::AbsolutePointerPhase::kUp,
            point.x, point.y, 0.0f, timestamp);
        switch_contacts.erase(touch.finger_id);
        continue;
      }
      next.emplace(touch.finger_id, point);
      service.SubmitPointer(1, touch.finger_id,
          switch_contacts.contains(touch.finger_id) ? rex::input::AbsolutePointerPhase::kMove :
                                                    rex::input::AbsolutePointerPhase::kDown,
          point.x, point.y, 1.0f, timestamp);
    }
    for (const auto& [finger, point] : switch_contacts) {
      if (!next.contains(finger))
        service.SubmitPointer(1, finger, rex::input::AbsolutePointerPhase::kUp,
            point.x, point.y, 0.0f, timestamp);
    }
    switch_contacts = std::move(next);
  }
#endif
}

}  // namespace TouchHost
