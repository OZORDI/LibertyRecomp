/**
 * @file        ui/window_sdl.cpp
 * @brief       SDL3 implementation of the Window abstraction
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's window_win.cc (Ben Vanik, 2020).
 */

#include <rex/ui/window_sdl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

#define UTF_CPP_CPLUSPLUS 201703L  // -fno-char8_t
#include <utf8.h>

#include <rex/cvar.h>
#include <rex/graphics/video_mode_util.h>
#include <rex/input/input_trace.h>
#include <rex/input/absolute_pointer.h>
#include <rex/input/sdl/pointer_clock.h>
#include <rex/logging.h>
#include <rex/diagnostics/policy.h>
#include <rex/platform.h>
#include <rex/ui/flags.h>
#include <rex/ui/sdl_virtual_key.h>

#if REX_PLATFORM_WIN32
#include <rex/ui/surface_win.h>
#elif REX_PLATFORM_MAC
#include <SDL3/SDL_metal.h>
#include <rex/ui/surface_mac.h>
#if !REX_PLATFORM_IOS
#include "accelerated_pointer_mac.h"
#include "sdl_mouse_motion_policy.h"
#endif
#elif REX_PLATFORM_ANDROID
#include <rex/ui/surface_android.h>
#elif REX_PLATFORM_GNU_LINUX
#include <X11/Xlib-xcb.h>
#include <rex/ui/surface_gnulinux.h>
#endif

namespace rex::ui {

namespace {

constexpr Uint32 kDeferredPaintDelayMs = 1;

struct DeferredPaintRequest {
  uint32_t event_type;
  SDL_WindowID window_id;
  uint32_t ticket;
  std::shared_ptr<PaintWakeupState> state;
  uint64_t due_host_ns = 0;
};

Uint64 DeferredPaintTimerCallback(void* userdata, SDL_TimerID, Uint64) {
  std::unique_ptr<DeferredPaintRequest> request(static_cast<DeferredPaintRequest*>(userdata));
  if (!request->state->IsCurrent(request->ticket)) return 0;
  if (request->due_host_ns) REXLOG_INFO(
      "FramePacer timer=fired ticket={} due-host-ns={} actual-host-ns={}",
      request->ticket, request->due_host_ns, FramePacerNowNs());
  SDL_Event event{};
  event.type = request->event_type;
  event.user.windowID = request->window_id;
  event.user.code = static_cast<Sint32>(request->ticket);
  if (!SDL_PushEvent(&event)) request->state->Complete(request->ticket);
  return 0;
}

uint32_t ResolveWindowWidth(uint32_t requested_width) {
  if (REXCVAR_GET(window_width) > 0) {
    return uint32_t(REXCVAR_GET(window_width));
  }
  if (!rex::cvar::HasNonDefaultValue("window_width")) {
    if (rex::cvar::HasNonDefaultValue("video_mode_width") && REXCVAR_GET(video_mode_width) > 0) {
      return uint32_t(std::clamp(REXCVAR_GET(video_mode_width), 1, 8192));
    }
    int32_t preset_width = 0;
    int32_t preset_height = 0;
    if (rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(preset_width,
                                                                       preset_height)) {
      return uint32_t(std::clamp(preset_width, 1, 8192));
    }
  }
  return requested_width;
}

uint32_t ResolveWindowHeight(uint32_t requested_height) {
  if (REXCVAR_GET(window_height) > 0) {
    return uint32_t(REXCVAR_GET(window_height));
  }
  if (!rex::cvar::HasNonDefaultValue("window_height")) {
    if (rex::cvar::HasNonDefaultValue("video_mode_height") && REXCVAR_GET(video_mode_height) > 0) {
      return uint32_t(std::clamp(REXCVAR_GET(video_mode_height), 1, 8192));
    }
    int32_t preset_width = 0;
    int32_t preset_height = 0;
    if (rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(preset_width,
                                                                       preset_height)) {
      return uint32_t(std::clamp(preset_height, 1, 8192));
    }
  }
  return requested_height;
}

// SDL timer callback (runs on SDL's timer thread): defer the actual hide to
// the UI thread. The deferred function only touches the global SDL cursor and
// the window's nonvirtual cursor-visibility getter; the window owns the timer
// and removes it before destroying the SDL window.
Uint32 CursorAutoHideTimerCallback(void* userdata, SDL_TimerID timer_id, Uint32 interval) {
  (void)timer_id;
  (void)interval;
  auto* window = static_cast<WindowSDL*>(userdata);
  window->app_context().CallInUIThreadDeferred([window] {
    if (window->GetCursorVisibility() == Window::CursorVisibility::kAutoHidden) {
      SDL_HideCursor();
    }
  });
  return 0;  // One-shot.
}

MouseEvent::Button TranslateSDLMouseButton(Uint8 button) {
  switch (button) {
    case SDL_BUTTON_LEFT:
      return MouseEvent::Button::kLeft;
    case SDL_BUTTON_RIGHT:
      return MouseEvent::Button::kRight;
    case SDL_BUTTON_MIDDLE:
      return MouseEvent::Button::kMiddle;
    case SDL_BUTTON_X1:
      return MouseEvent::Button::kX1;
    case SDL_BUTTON_X2:
      return MouseEvent::Button::kX2;
    default:
      return MouseEvent::Button::kNone;
  }
}

}  // namespace

std::unique_ptr<Window> Window::Create(WindowedAppContext& app_context,
                                       const std::string_view title, uint32_t desired_logical_width,
                                       uint32_t desired_logical_height) {
  desired_logical_width = ResolveWindowWidth(desired_logical_width);
  desired_logical_height = ResolveWindowHeight(desired_logical_height);
  return std::make_unique<WindowSDL>(app_context, title, desired_logical_width,
                                     desired_logical_height);
}

WindowSDL::WindowSDL(WindowedAppContext& app_context, const std::string_view title,
                     uint32_t desired_logical_width, uint32_t desired_logical_height)
    : Window(app_context, title, desired_logical_width, desired_logical_height) {}

WindowSDL::~WindowSDL() {
  EnterDestructor();
  DestroySDLWindow();
}

bool WindowSDL::OpenImpl() {
  paint_wakeup_ = std::make_shared<PaintWakeupState>();
  // SDL window coordinates are physical pixels on Windows and X11.
  SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
#if REX_PLATFORM_MAC
  flags |= SDL_WINDOW_METAL;
#endif
  sdl_window_ = SDL_CreateWindow(GetTitle().c_str(), int(SizeToPhysical(GetDesiredLogicalWidth())),
                                 int(SizeToPhysical(GetDesiredLogicalHeight())), flags);
  if (!sdl_window_) {
    REXLOG_ERROR("SDL_CreateWindow failed: {}", SDL_GetError());
    return false;
  }
  sdl_window_id_ = SDL_GetWindowID(sdl_window_);
  sdl_app_context().RegisterWindow(sdl_window_id_, this);

#if REX_PLATFORM_MAC
  // Create the Metal view before any fullscreen/display sizing changes so the
  // drawable tracks the initial transition as part of SDL's native lifecycle.
  if (!GetOrCreateMetalLayer()) {
    DestroySDLWindow();
    return false;
  }
#endif

  // Center on the requested display before fullscreen so SDL resolves
  // fullscreen against it. 1-based enumeration order; 0 = system default.
  if (int32_t monitor_index = REXCVAR_GET(monitor); monitor_index > 0) {
    int display_count = 0;
    SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
    if (displays) {
      if (monitor_index <= display_count) {
        SDL_DisplayID display = displays[monitor_index - 1];
        SDL_SetWindowPosition(sdl_window_, SDL_WINDOWPOS_CENTERED_DISPLAY(display),
                              SDL_WINDOWPOS_CENTERED_DISPLAY(display));
      } else {
        REXLOG_WARN("monitor cvar is {} but only {} display(s) present; using default",
                    monitor_index, display_count);
      }
      SDL_free(displays);
    }
  }

  if (IsFullscreen()) {
    // Borderless desktop fullscreen (a NULL display mode is SDL3's default).
    if (!SDL_SetWindowFullscreen(sdl_window_, true)) {
      REXLOG_ERROR("SDL_SetWindowFullscreen failed: {}", SDL_GetError());
      DestroySDLWindow();
      return false;
    }
  }
  // SDL3 requires explicit opt-in for text input events.
  SDL_StartTextInput(sdl_window_);
  ApplyCursorVisibilityNow();
  if (!SDL_ShowWindow(sdl_window_)) {
    REXLOG_ERROR("SDL_ShowWindow failed: {}", SDL_GetError());
    DestroySDLWindow();
    return false;
  }

  // Fullscreen transitions may be asynchronous. Synchronize when possible so
  // the first surface observes final geometry, but a timeout only means the
  // transition is still pending. SDL window events will update the surface.
  if (IsFullscreen() && !SDL_SyncWindow(sdl_window_)) {
    REXLOG_WARN("SDL_SyncWindow timed out while entering fullscreen; continuing asynchronously");
  }


  // Actualize state for the common Window code. Listener dispatch is handled
  // by Window::Open after OpenImpl returns; these only record initial state.
  int pixel_width = 0;
  int pixel_height = 0;
  SDL_GetWindowSizeInPixels(sdl_window_, &pixel_width, &pixel_height);
  WindowDestructionReceiver destruction_receiver(this);
  OnActualSizeUpdate(uint32_t(pixel_width), uint32_t(pixel_height), destruction_receiver);
  if (destruction_receiver.IsWindowDestroyed()) {
    return true;
  }
  RefreshPhysicalSafeArea();
  if (SDL_GetWindowFlags(sdl_window_) & SDL_WINDOW_INPUT_FOCUS) {
    OnFocusUpdate(true, destruction_receiver);
  }
  return true;
}

void WindowSDL::RequestCloseImpl() {
  PerformClose();
}

void WindowSDL::PerformClose() {
  WindowDestructionReceiver destruction_receiver(this);
  OnBeforeClose(destruction_receiver);
  if (destruction_receiver.IsWindowDestroyed()) {
    return;
  }
  DestroySDLWindow();
  OnAfterClose();
}

void WindowSDL::DestroySDLWindow() {
  paint_wakeup_->Stop();
  if (cursor_hide_timer_) {
    SDL_RemoveTimer(cursor_hide_timer_);
    cursor_hide_timer_ = 0;
  }
#if REX_PLATFORM_MAC
#if !REX_PLATFORM_IOS
  if (accelerated_pointer_monitor_) {
    RemoveAcceleratedPointerMonitor(accelerated_pointer_monitor_);
    accelerated_pointer_monitor_ = nullptr;
  }
#endif
  DestroyMetalView();
#endif
  if (sdl_window_) {
    sdl_app_context().UnregisterWindow(sdl_window_id_);
    SDL_DestroyWindow(sdl_window_);
    sdl_window_ = nullptr;
    sdl_window_id_ = 0;
  }
}

#if REX_PLATFORM_MAC
void WindowSDL::DestroyMetalView() {
  if (!sdl_metal_view_) {
    return;
  }
  SDL_Metal_DestroyView(static_cast<SDL_MetalView>(sdl_metal_view_));
  sdl_metal_view_ = nullptr;
}

void* WindowSDL::GetOrCreateMetalLayer() {
  if (!sdl_window_) {
    return nullptr;
  }
  if (!sdl_metal_view_) {
    sdl_metal_view_ = SDL_Metal_CreateView(sdl_window_);
    if (!sdl_metal_view_) {
      REXLOG_ERROR("SDL_Metal_CreateView failed: {}", SDL_GetError());
      return nullptr;
    }
  }
  void* layer = SDL_Metal_GetLayer(static_cast<SDL_MetalView>(sdl_metal_view_));
  if (!layer) {
    REXLOG_ERROR("SDL_Metal_GetLayer failed: {}", SDL_GetError());
  } else {
    ConfigureMetalLayerForPresentation(layer);
  }
  return layer;
}
#endif

void* WindowSDL::GetNativeWindowHandle() const {
  if (!sdl_window_) {
    return nullptr;
  }
#if REX_PLATFORM_WIN32
  return SDL_GetPointerProperty(SDL_GetWindowProperties(sdl_window_),
                                SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#elif REX_PLATFORM_MAC
  return SDL_GetPointerProperty(SDL_GetWindowProperties(sdl_window_),
#if REX_PLATFORM_IOS
                                SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
#else
                                SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
#endif
#elif REX_PLATFORM_ANDROID
  return SDL_GetPointerProperty(SDL_GetWindowProperties(sdl_window_),
                                SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
#else
  return nullptr;
#endif
}

bool WindowSDL::IsHDREnabled() const {
  if (!sdl_window_) {
    return false;
  }
  return SDL_GetBooleanProperty(SDL_GetWindowProperties(sdl_window_),
                                SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
}

float WindowSDL::GetSDRWhiteLevel() const {
  if (!sdl_window_) {
    return 1.0f;
  }
  return SDL_GetFloatProperty(SDL_GetWindowProperties(sdl_window_),
                              SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0f);
}

float WindowSDL::GetHDRHeadroom() const {
  if (!sdl_window_) {
    return 1.0f;
  }
  return SDL_GetFloatProperty(SDL_GetWindowProperties(sdl_window_),
                              SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.0f);
}

uint32_t WindowSDL::GetLatestDpiImpl() const {
  float scale = sdl_window_ ? SDL_GetWindowDisplayScale(sdl_window_)
                            : SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
  if (scale <= 0.0f) {
    return GetMediumDpi();
  }
  return uint32_t(scale * float(GetMediumDpi()) + 0.5f);
}

void WindowSDL::ApplyNewFullscreen() {
  if (!sdl_window_) {
    return;
  }
  SDL_SetWindowFullscreen(sdl_window_, IsFullscreen());
}

void WindowSDL::ApplyNewTitle() {
  if (!sdl_window_) {
    return;
  }
  SDL_SetWindowTitle(sdl_window_, GetTitle().c_str());
}

void WindowSDL::ApplyNewMouseCapture() {
  SDL_CaptureMouse(true);
}

void WindowSDL::ApplyNewMouseRelease() {
  SDL_CaptureMouse(false);
}

bool WindowSDL::SetRelativeMouseMode(bool enabled) {
  bool success = false;
  if (!app_context().CallInUIThreadSynchronous([this, enabled, &success] {
        if (!sdl_window_) {
          return;
        }

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
        if (!enabled && accelerated_pointer_monitor_) {
          RemoveAcceleratedPointerMonitor(accelerated_pointer_monitor_);
          accelerated_pointer_monitor_ = nullptr;
        }
#endif

        if (!SDL_SetWindowRelativeMouseMode(sdl_window_, enabled)) {
          REXLOG_ERROR("SDL_SetWindowRelativeMouseMode({}) failed: {}", enabled,
                       SDL_GetError());
          return;
        }

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
        if (enabled && !accelerated_pointer_monitor_) {
          accelerated_pointer_monitor_ = InstallAcceleratedPointerMonitor(
              GetNativeWindowHandle(), &WindowSDL::AcceleratedPointerCallbackThunk, this);
          if (!accelerated_pointer_monitor_) {
            REXLOG_ERROR("Failed to install the macOS accelerated pointer monitor");
            SDL_SetWindowRelativeMouseMode(sdl_window_, false);
            return;
          }
        }
#endif
        success = true;
      })) {
    REXLOG_ERROR("Unable to dispatch relative mouse mode change to the UI thread");
  }
  return success;
}

void WindowSDL::ApplyNewCursorVisibility(CursorVisibility old_cursor_visibility) {
  (void)old_cursor_visibility;
  ApplyCursorVisibilityNow();
}

void WindowSDL::ApplyCursorVisibilityNow() {
  switch (GetCursorVisibility()) {
    case CursorVisibility::kVisible:
      if (cursor_hide_timer_) {
        SDL_RemoveTimer(cursor_hide_timer_);
        cursor_hide_timer_ = 0;
      }
      SDL_ShowCursor();
      break;
    case CursorVisibility::kHidden:
      if (cursor_hide_timer_) {
        SDL_RemoveTimer(cursor_hide_timer_);
        cursor_hide_timer_ = 0;
      }
      SDL_HideCursor();
      break;
    case CursorVisibility::kAutoHidden:
      // Hide immediately (see the contract in window.h: switching to
      // kAutoHidden hides instantly, e.g. when entering fullscreen); the
      // mouse-motion handler reveals the cursor and re-arms the timer.
      SDL_HideCursor();
      break;
  }
}

void WindowSDL::RearmCursorAutoHideTimer() {
  if (cursor_hide_timer_) {
    SDL_RemoveTimer(cursor_hide_timer_);
  }
  cursor_hide_timer_ =
      SDL_AddTimer(GetCursorAutoHideDelayMs(), CursorAutoHideTimerCallback, this);
}

void WindowSDL::FocusImpl() {
  if (!sdl_window_) {
    return;
  }
  SDL_RaiseWindow(sdl_window_);
}

std::unique_ptr<Surface> WindowSDL::CreateSurfaceImpl(Surface::TypeFlags allowed_types) {
  if (!sdl_window_) {
    return nullptr;
  }
#if REX_PLATFORM_WIN32
  if (allowed_types & Surface::kTypeFlag_Win32Hwnd) {
    SDL_PropertiesID props = SDL_GetWindowProperties(sdl_window_);
    HWND hwnd = static_cast<HWND>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    HINSTANCE hinstance = static_cast<HINSTANCE>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr));
    if (hwnd) {
      return std::make_unique<Win32HwndSurface>(hinstance, hwnd);
    }
  }
#elif REX_PLATFORM_MAC
  if (allowed_types & Surface::kTypeFlag_CAMetalLayer) {
    if (void* layer = GetOrCreateMetalLayer()) {
      return std::make_unique<CAMetalLayerSurface>(sdl_window_, layer);
    }
  }
#elif REX_PLATFORM_ANDROID
  if (allowed_types & Surface::kTypeFlag_AndroidNativeWindow) {
    auto* native_window = static_cast<ANativeWindow*>(GetNativeWindowHandle());
    if (native_window) return std::make_unique<AndroidNativeWindowSurface>(native_window);
  }
#elif REX_PLATFORM_GNU_LINUX
  if (allowed_types & Surface::kTypeFlag_XcbWindow) {
    SDL_PropertiesID props = SDL_GetWindowProperties(sdl_window_);
    auto* display = static_cast<Display*>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    auto x11_window = static_cast<xcb_window_t>(
        SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    if (display && x11_window) {
      return std::make_unique<XcbWindowSurface>(XGetXCBConnection(display), x11_window);
    }
  }
#endif
  return nullptr;
}

void WindowSDL::RequestPaintImpl() {
  const uint32_t ticket = paint_wakeup_->Request(SDL_GetTicksNS());
  if (!ticket) return;
  SDL_Event event{};
  event.type = sdl_app_context().paint_event_type();
  event.user.windowID = sdl_window_id_;
  event.user.code = static_cast<Sint32>(ticket);
  if (!SDL_PushEvent(&event)) paint_wakeup_->Complete(ticket);
}

void WindowSDL::RequestPaintAtUITickImpl() {
  RequestPaintAfterImpl(kDeferredPaintDelayMs);
}

void WindowSDL::RequestPaintAfterImpl(uint32_t delay_ms) {
  RequestPaintAfterNanosecondsImpl(uint64_t(delay_ms) * 1'000'000);
}

void WindowSDL::RequestPaintAfterNanosecondsImpl(uint64_t delay_ns) {
  delay_ns = std::clamp<uint64_t>(delay_ns, 1, 1'000'000'000);
  const uint32_t ticket = paint_wakeup_->Request(SDL_GetTicksNS() + delay_ns);
  if (!ticket) return;
  const bool trace = rex::diagnostics::IsEnabled(rex::diagnostics::Category::kPresenter);
  const uint64_t due_host_ns = trace ? FramePacer::Add(FramePacerNowNs(), delay_ns) : 0;
  if (trace) REXLOG_INFO("FramePacer timer=request ticket={} delay-ns={} due-host-ns={}",
                         ticket, delay_ns, due_host_ns);
  auto request = std::make_unique<DeferredPaintRequest>(DeferredPaintRequest{
      sdl_app_context().paint_event_type(), sdl_window_id_, ticket, paint_wakeup_, due_host_ns});
  if (!SDL_AddTimerNS(delay_ns, DeferredPaintTimerCallback, request.get())) {
    paint_wakeup_->Complete(ticket);
    REXLOG_WARN("SDL_AddTimerNS failed for paint scheduling: {}", SDL_GetError());
    RequestPaintImpl();
    return;
  }
  request.release();
}

void WindowSDL::HandlePaintEvent(uint32_t ticket) {
  if (paint_wakeup_->Complete(ticket)) {
    if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kPresenter))
      REXLOG_INFO("FramePacer timer=event ticket={} actual-host-ns={}", ticket, FramePacerNowNs());
    OnPaint();
  }
}

void WindowSDL::HandleWindowEvent(SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
      rex::input::GetAbsolutePointerService().CancelAll(rex::input::sdl::PointerEventTimestamp(event.common.timestamp));
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
      rex::input::GetAbsolutePointerService().SetFocused(false, rex::input::sdl::PointerEventTimestamp(event.common.timestamp));
      break;
  }
  WindowDestructionReceiver destruction_receiver(this);
  switch (event.type) {
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      OnActualSizeUpdate(uint32_t(event.window.data1), uint32_t(event.window.data2),
                         destruction_receiver);
      if (!destruction_receiver.IsWindowDestroyed()) {
        RefreshPhysicalSafeArea();
      }
      break;
    case SDL_EVENT_WINDOW_RESIZED: {
      // Track the user-driven size as the desired size for the normal state
      // only (mirrors the Win32 WM_SIZE handling).
      SDL_WindowFlags flags = SDL_GetWindowFlags(sdl_window_);
      if (!(flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
        OnDesiredLogicalSizeUpdate(SizeToLogical(uint32_t(event.window.data1)),
                                   SizeToLogical(uint32_t(event.window.data2)));
      }
      RefreshPhysicalSafeArea();
      break;
    }
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
      UISetupEvent e(this);
      OnDpiChanged(e, destruction_receiver);
      if (!destruction_receiver.IsWindowDestroyed()) {
        RefreshPhysicalSafeArea();
      }
      break;
    }
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED: {
      MonitorUpdateEvent e(this, true);
      OnMonitorUpdate(e);
      RefreshPhysicalSafeArea();
      break;
    }
    case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
      RefreshPhysicalSafeArea();
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: {
      int width = 0, height = 0;
      SDL_GetWindowSizeInPixels(sdl_window_, &width, &height);
      OnActualSizeUpdate(uint32_t(width), uint32_t(height), destruction_receiver);
      if (destruction_receiver.IsWindowDestroyed()) break;
      RefreshPhysicalSafeArea();
      OnFocusUpdate(true, destruction_receiver);
      break;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      OnFocusUpdate(false, destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
      // The platform cannot retain the previous image; force the paint.
      OnPaint(true);
      break;
    case SDL_EVENT_WINDOW_MINIMIZED:
      OnMinimized(destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_RESTORED:
      OnRestored(destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      // SDL destroys nothing on its own; this is the veto point.
      if (SendCloseRequestToListeners(destruction_receiver)) {
        if (!destruction_receiver.IsWindowDestroyed()) {
          PerformClose();
        }
      }
      break;
    default:
      break;
  }
}

bool WindowSDL::GetPhysicalSafeArea(int32_t& x_out, int32_t& y_out, int32_t& width_out,
                                    int32_t& height_out) const {
  if (physical_safe_area_.w <= 0 || physical_safe_area_.h <= 0) {
    return Window::GetPhysicalSafeArea(x_out, y_out, width_out, height_out);
  }
  x_out = physical_safe_area_.x;
  y_out = physical_safe_area_.y;
  width_out = physical_safe_area_.w;
  height_out = physical_safe_area_.h;
  return true;
}

void WindowSDL::RefreshPhysicalSafeArea() {
  SDL_Rect logical_safe_area{};
  if (!sdl_window_ || !SDL_GetWindowSafeArea(sdl_window_, &logical_safe_area)) {
    physical_safe_area_.x = 0;
    physical_safe_area_.y = 0;
    physical_safe_area_.w = int(GetActualPhysicalWidth());
    physical_safe_area_.h = int(GetActualPhysicalHeight());
    return;
  }

  float density = SDL_GetWindowPixelDensity(sdl_window_);
  if (!std::isfinite(density) || density <= 0.0f) {
    density = 1.0f;
  }
  const double left = std::ceil(double(logical_safe_area.x) * double(density));
  const double top = std::ceil(double(logical_safe_area.y) * double(density));
  const double right =
      std::floor(double(logical_safe_area.x + logical_safe_area.w) * double(density));
  const double bottom =
      std::floor(double(logical_safe_area.y + logical_safe_area.h) * double(density));
  physical_safe_area_.x = int(left);
  physical_safe_area_.y = int(top);
  physical_safe_area_.w = std::max(int(right - left), 0);
  physical_safe_area_.h = std::max(int(bottom - top), 0);
}

void WindowSDL::HandleDropEvent(SDL_Event& event) {
  WindowDestructionReceiver destruction_receiver(this);
  FileDropEvent e(this, std::filesystem::path(event.drop.data));
  OnFileDrop(e, destruction_receiver);
}

void WindowSDL::HandleKeyEvent(SDL_Event& event) {
  VirtualKey virtual_key = TranslateSDLScancode(event.key.scancode);
  const uint64_t trace_sequence = rex::input::IsInputTraceEnabled()
                                      ? rex::input::NextInputTraceSequence()
                                      : 0;
  if (trace_sequence != 0) {
    REXLOG_INFO(
        "input-e2e: seq={} stage=sdl-key key-name={} vk={} type={} down={} "
        "repeat={} scancode={} key={} window={} keyboard={}",
        trace_sequence,
        rex::input::InputTraceVirtualKeyName(static_cast<uint32_t>(virtual_key)),
        static_cast<uint32_t>(virtual_key),
        static_cast<uint32_t>(event.type),
        event.type == SDL_EVENT_KEY_DOWN, event.key.repeat,
        static_cast<uint32_t>(event.key.scancode), static_cast<uint32_t>(event.key.key),
        event.key.windowID, event.key.which);
  }
  if (virtual_key == VirtualKey::kNone) {
    if (trace_sequence != 0) {
      REXLOG_INFO("input-e2e: seq={} stage=window-dispatch result=unmapped", trace_sequence);
    }
    return;
  }
  SDL_Keymod mod = event.key.mod;
  KeyEvent e(this, virtual_key, /*repeat_count=*/1,
             /*prev_state=*/event.key.repeat,
             /*modifier_shift_pressed=*/(mod & SDL_KMOD_SHIFT) != 0,
             /*modifier_ctrl_pressed=*/(mod & SDL_KMOD_CTRL) != 0,
             /*modifier_alt_pressed=*/(mod & SDL_KMOD_ALT) != 0,
             /*modifier_super_pressed=*/(mod & SDL_KMOD_GUI) != 0,
             trace_sequence);
  WindowDestructionReceiver destruction_receiver(this);
  if (event.type == SDL_EVENT_KEY_DOWN) {
    OnKeyDown(e, destruction_receiver);
  } else {
    OnKeyUp(e, destruction_receiver);
  }
}

void WindowSDL::HandleTextInputEvent(SDL_Event& event) {
  // Replicate the Win32 WM_CHAR behavior: one OnKeyChar per codepoint with
  // the character code in the virtual key slot.
  const char* text = event.text.text;
  if (!text || !*text) {
    return;
  }
  WindowDestructionReceiver destruction_receiver(this);
  const char* it = text;
  const char* end = text + std::strlen(text);
  while (it < end) {
    uint32_t codepoint = utf8::unchecked::next(it);
    KeyEvent e(this, VirtualKey(codepoint), 1, false, false, false, false, false);
    OnKeyChar(e, destruction_receiver);
    if (destruction_receiver.IsWindowDestroyed()) {
      return;
    }
  }
}

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
void WindowSDL::AcceleratedPointerCallbackThunk(void* userdata, float delta_x, float delta_y) {
  static_cast<WindowSDL*>(userdata)->HandleAcceleratedPointerMotion(delta_x, delta_y);
}

void WindowSDL::HandleAcceleratedPointerMotion(float delta_x, float delta_y) {
  WindowDestructionReceiver destruction_receiver(this);
  MouseEvent e(this, MouseEvent::Button::kNone, 0, 0, 0, 0, delta_x, delta_y, true,
               MouseEvent::MotionSource::kSystemAccelerated);
  OnMouseMove(e, destruction_receiver);
}
#endif

void WindowSDL::HandleMouseEvent(SDL_Event& event) {
  // SDL may synthesize a virtual mouse from touch. Touch has an independent
  // absolute-pointer path, so never let this duplicate enter relative camera
  // motion, mouse buttons, or UI a second time.
  if ((event.type == SDL_EVENT_MOUSE_MOTION && event.motion.which == SDL_TOUCH_MOUSEID) ||
      ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
       event.button.which == SDL_TOUCH_MOUSEID) ||
      (event.type == SDL_EVENT_MOUSE_WHEEL && event.wheel.which == SDL_TOUCH_MOUSEID)) {
    return;
  }
  // SDL3 reports float window coordinates; listeners expect physical pixels.
  float density = sdl_window_ ? SDL_GetWindowPixelDensity(sdl_window_) : 1.0f;
  if (density <= 0.0f) {
    density = 1.0f;
  }
  WindowDestructionReceiver destruction_receiver(this);
  switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION: {
      if (GetCursorVisibility() == CursorVisibility::kAutoHidden) {
        SDL_ShowCursor();
        RearmCursorAutoHideTimer();
      }

      MouseEvent::MotionSource motion_source = MouseEvent::MotionSource::kGeneric;
#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
      switch (ClassifySdlMouseMotion(event.motion.which, accelerated_pointer_monitor_ != nullptr)) {
        case SdlMouseMotionRoute::kSuppressAcceleratedDuplicate:
          break;
        case SdlMouseMotionRoute::kRawMouse:
          motion_source = MouseEvent::MotionSource::kRawMouse;
          [[fallthrough]];
        case SdlMouseMotionRoute::kGeneric: {
          MouseEvent e(this, MouseEvent::Button::kNone, int32_t(event.motion.x * density),
                       int32_t(event.motion.y * density), 0, 0, event.motion.xrel,
                       event.motion.yrel, true, motion_source);
          OnMouseMove(e, destruction_receiver);
          break;
        }
      }
#else
      MouseEvent e(this, MouseEvent::Button::kNone, int32_t(event.motion.x * density),
                   int32_t(event.motion.y * density), 0, 0, event.motion.xrel, event.motion.yrel,
                   true, motion_source);
      OnMouseMove(e, destruction_receiver);
#endif
      break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
      MouseEvent e(this, TranslateSDLMouseButton(event.button.button),
                   int32_t(event.button.x * density), int32_t(event.button.y * density));
      if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        OnMouseDown(e, destruction_receiver);
      } else {
        OnMouseUp(e, destruction_receiver);
      }
      break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
      MouseEvent e(this, MouseEvent::Button::kNone, int32_t(event.wheel.mouse_x * density),
                   int32_t(event.wheel.mouse_y * density),
                   int32_t(event.wheel.x * float(MouseEvent::kScrollPerDetent)),
                   int32_t(event.wheel.y * float(MouseEvent::kScrollPerDetent)));
      OnMouseWheel(e, destruction_receiver);
      break;
    }
    default:
      break;
  }
}

void WindowSDL::HandleTouchEvent(SDL_Event& event) {
  // Trackpads can also emit SDL finger events. Only a direct screen contact
  // may own a game touch control; relative/indirect devices keep mouse semantics.
  // A disconnected device can already be absent from SDL at cancellation.
  // The pointer service ignores terminal events for unknown device/finger IDs.
  if (event.type != SDL_EVENT_FINGER_CANCELED &&
      SDL_GetTouchDeviceType(event.tfinger.touchID) != SDL_TOUCH_DEVICE_DIRECT) return;
  if (event.tfinger.touchID == SDL_MOUSE_TOUCHID) {
    return;
  }

  TouchEvent::Action action;
  switch (event.type) {
    case SDL_EVENT_FINGER_DOWN:
      action = TouchEvent::Action::kDown;
      break;
    case SDL_EVENT_FINGER_MOTION:
      action = TouchEvent::Action::kMove;
      break;
    case SDL_EVENT_FINGER_UP:
      action = TouchEvent::Action::kUp;
      break;
    case SDL_EVENT_FINGER_CANCELED:
      action = TouchEvent::Action::kCancel;
      break;
    default:
      return;
  }

  const auto pixel_width = GetActualPhysicalWidth();
  const auto pixel_height = GetActualPhysicalHeight();
  if (!pixel_width || !pixel_height) {
    return;
  }

  TouchEvent touch(this, uint64_t(event.tfinger.touchID), uint64_t(event.tfinger.fingerID), action,
                   event.tfinger.x * float(pixel_width), event.tfinger.y * float(pixel_height),
                   event.tfinger.pressure, rex::input::sdl::PointerEventTimestamp(event.tfinger.timestamp));
  WindowDestructionReceiver destruction_receiver(this);
  OnTouchEvent(touch, destruction_receiver);
}

}  // namespace rex::ui
