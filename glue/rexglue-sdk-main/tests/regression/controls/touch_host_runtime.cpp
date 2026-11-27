// Exercise the real SDL watch and pump. Only SDL, inventory enumeration, and
// title lifecycle functions are replaced so this needs no touchscreen or window.
#include "context_touch_host.cpp"
#include "touch_activity_samples.h"

#include <cassert>
#include <iostream>

using namespace rex::input;
using namespace activity_samples;

namespace {
int width = 640, height = 360;
int logical_queries = 0, pixel_queries = 0, safe_queries = 0;
Uint64 source_now = kReverseNs;

void Finger(SDL_EventType type, SDL_FingerID id, float x = 0.5f) {
  SDL_Event event{};
  event.tfinger = {.type = type, .timestamp = kBeginNs, .touchID = 1, .fingerID = id,
                   .x = x, .y = 0.5f, .pressure = 1, .windowID = 1};
  TouchHost::OnSDLEvent(event);
}
void WindowEvent(SDL_EventType type, Uint64 timestamp) {
  SDL_Event event{};
  event.window = {.type = type, .timestamp = timestamp, .windowID = 1};
  TouchHost::OnSDLEvent(event);
}
std::vector<AbsolutePointerEvent> Drain() {
  AbsolutePointerEvent event;
  std::vector<AbsolutePointerEvent> events;
  while (TryDequeueAbsolutePointerEvent(&event)) events.push_back(event);
  return events;
}
}  // namespace

Uint64 SDLCALL SDL_GetTicksNS() { return source_now; }
SDL_WindowID SDLCALL SDL_GetWindowID(SDL_Window*) { return 1; }
SDL_WindowFlags SDLCALL SDL_GetWindowFlags(SDL_Window*) { return SDL_WINDOW_INPUT_FOCUS; }
SDL_TouchDeviceType SDLCALL SDL_GetTouchDeviceType(SDL_TouchID) { return SDL_TOUCH_DEVICE_DIRECT; }
bool SDLCALL SDL_GetWindowSize(SDL_Window*, int* w, int* h) {
  ++logical_queries;
  *w = width; *h = height;
  return true;
}
bool SDLCALL SDL_GetWindowSizeInPixels(SDL_Window*, int* w, int* h) {
  ++pixel_queries;
  *w = width; *h = height;
  return true;
}
bool SDLCALL SDL_GetWindowSafeArea(SDL_Window*, SDL_Rect* rect) {
  ++safe_queries;
  *rect = {0, 0, width, height};
  return true;
}
void rex::input::sdl::PhysicalDeviceInventory::Refresh(uint64_t, bool) {}
namespace gta4::input {
void InitializeContextTouchControls() noexcept {}
void ShutdownContextTouchControls() noexcept {}
void ConfigureContextTouchSettings(const std::filesystem::path&) noexcept {}
bool FlushContextTouchSettings() noexcept { std::abort(); }  // Forbidden on watch/pump paths.
}

int main() {
  TouchHost::AttachSDLWindow(reinterpret_cast<SDL_Window*>(1));
  const auto earliest = RebasePointerTimestamp(kBeginNs, source_now, PointerMonotonicNanoseconds());
  Finger(SDL_EVENT_FINGER_DOWN, 1);
  const auto latest = RebasePointerTimestamp(kBeginNs, source_now, PointerMonotonicNanoseconds());
  for (int i = 0; i < 30; ++i) Finger(SDL_EVENT_FINGER_MOTION, 1);
  source_now = kExpiredNs;  // Simulate a stalled pump after arrival.
  TouchHost::PumpSDLEvents();
  const auto initial = Drain();
  assert(initial.size() == 31 && initial.front().timestamp_ns >= earliest && initial.front().timestamp_ns <= latest);
  assert(logical_queries == 1 && pixel_queries == 1 && safe_queries == 1);
  std::cout << "PASS SDL event age survives a delayed pump and motion does not query geometry\n";

  std::swap(width, height);
  WindowEvent(SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, kReverseNs);
  TouchHost::PumpSDLEvents();
  assert(Drain().at(0).phase == AbsolutePointerPhase::kCancel);
  assert(logical_queries == 2 && pixel_queries == 2 && safe_queries == 2);
  TouchHost::UpdatePresentation(width, height, width, 360);
  Finger(SDL_EVENT_FINGER_DOWN, 2);
  TouchHost::PumpSDLEvents();
  const auto owner = Drain().at(0);
  assert(owner.x == 180 && owner.y == 180);
  width = 0;
  WindowEvent(SDL_EVENT_WINDOW_RESIZED, kReverseNs);
  Finger(SDL_EVENT_FINGER_DOWN, 3);
  TouchHost::PumpSDLEvents();
  const auto invalid = Drain();
  assert(invalid.size() == 1 && invalid.front().phase == AbsolutePointerPhase::kCancel);
  width = 360;
  WindowEvent(SDL_EVENT_WINDOW_SAFE_AREA_CHANGED, kReverseNs);
  Finger(SDL_EVENT_FINGER_DOWN, 4);
  TouchHost::PumpSDLEvents();
  assert(Drain().at(0).phase == AbsolutePointerPhase::kDown);
  std::cout << "PASS rotation, invalid size and letterboxing preserve cancellation and mapped coordinates\n";

  for (size_t i = 0; i < 2 * AbsolutePointerService::kMaxQueuedEvents; ++i) {
    Finger(SDL_EVENT_FINGER_DOWN, 5);
    Finger(SDL_EVENT_FINGER_UP, 5);
    assert(TouchHost::pending_events.size() <= AbsolutePointerService::kMaxQueuedEvents);
  }
  WindowEvent(SDL_EVENT_WINDOW_FOCUS_GAINED, kBeginNs);
  WindowEvent(SDL_EVENT_WILL_ENTER_BACKGROUND, kMoveNs);
  // Cancellation must reach the pointer service even if the app never pumps.
  const auto cancelled = Drain();
  assert(cancelled.size() == 1 && cancelled.front().phase == AbsolutePointerPhase::kCancel);
  TouchHost::PumpSDLEvents();
  assert(Drain().empty() && !GetAbsolutePointerService().TouchControlsVisible(TouchControlsMode::kOn));
  WindowEvent(SDL_EVENT_DID_ENTER_FOREGROUND, source_now);
  TouchHost::PumpSDLEvents();
  assert(GetAbsolutePointerService().TouchControlsVisible(TouchControlsMode::kOn));
  std::cout << "PASS SDL lifecycle flood stays bounded and queued focus cannot undo immediate suspension\n";
}
