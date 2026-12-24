/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "hid/sdl3/sdl3_input_driver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/logging/log_category.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>

#include "hid/sdl3/joystick_update_gate.h"

namespace rex::hid::sdl3 {

namespace {

constexpr u32 kRumbleDurationMs = 0xFFFF;
constexpr size_t kMaxEventsBeforeFlush = 64;
// A connected pad that would not open is tried again this many times, this far apart.
constexpr int kOpenRetries = 5;
constexpr u64 kOpenRetryMs = 1000;

constexpr u8 kSubtypeGamepad = 0x01;
constexpr u8 kSubtypeWheel = 0x02;
constexpr u8 kSubtypeArcadeStick = 0x03;
constexpr u8 kSubtypeFlightStick = 0x04;
constexpr u8 kSubtypeDancePad = 0x05;
constexpr u8 kSubtypeGuitar = 0x06;
constexpr u8 kSubtypeDrumKit = 0x08;
constexpr u8 kSubtypeArcadePad = 0x13;
constexpr u16 kCapsWireless = 0x0002;
constexpr u16 kCapsNoNavigation = 0x0010;
constexpr u16 kSupportedButtons = 0xF3FF | kPadGuide;

// The events after which the set of pads may differ. A removal can bring only the joystick one.
bool IsDeviceEvent(u32 type) {
  return type == SDL_EVENT_JOYSTICK_ADDED || type == SDL_EVENT_JOYSTICK_REMOVED ||
         type == SDL_EVENT_GAMEPAD_ADDED || type == SDL_EVENT_GAMEPAD_REMOVED;
}

Error NotConnected() {
  return Error(ErrorCategory::kNotFound, "the pad disconnected");
}

bool NameContainsCI(const char* name, std::string_view needle) {
  if (!name || needle.empty()) {
    return false;
  }
  const std::string_view haystack(name);
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == static_cast<unsigned char>(b);
             }) != haystack.end();
}

u8 SDLTypeToSubtype(SDL_JoystickType type, const char* name) {
  switch (type) {
    case SDL_JOYSTICK_TYPE_GAMEPAD:
      if (NameContainsCI(name, "guitar")) {
        return kSubtypeGuitar;
      }
      if (NameContainsCI(name, "drum")) {
        return kSubtypeDrumKit;
      }
      if (NameContainsCI(name, "wheel")) {
        return kSubtypeWheel;
      }
      if (NameContainsCI(name, "dancepad") || NameContainsCI(name, "dance pad")) {
        return kSubtypeDancePad;
      }
      if (NameContainsCI(name, "flightstick") || NameContainsCI(name, "flight stick") ||
          NameContainsCI(name, "hotas")) {
        return kSubtypeFlightStick;
      }
      if (NameContainsCI(name, "arcadepad") || NameContainsCI(name, "arcade pad")) {
        return kSubtypeArcadePad;
      }
      if (NameContainsCI(name, "arcade")) {
        return kSubtypeArcadeStick;
      }
      return kSubtypeGamepad;
    case SDL_JOYSTICK_TYPE_WHEEL:
      return kSubtypeWheel;
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      return kSubtypeArcadeStick;
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      return kSubtypeFlightStick;
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      return kSubtypeDancePad;
    case SDL_JOYSTICK_TYPE_GUITAR:
      return kSubtypeGuitar;
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      return kSubtypeDrumKit;
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      return kSubtypeArcadePad;
    default:
      return kSubtypeGamepad;
  }
}

u8 GamepadSubtype(SDL_Gamepad* gamepad) {
  return SDLTypeToSubtype(SDL_GetJoystickType(SDL_GetGamepadJoystick(gamepad)),
                          SDL_GetGamepadName(gamepad));
}

PadType ToPadType(SDL_GamepadType type) {
  switch (type) {
    case SDL_GAMEPAD_TYPE_STANDARD:
      return PadType::kStandard;
    case SDL_GAMEPAD_TYPE_XBOX360:
      return PadType::kX360;
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return PadType::kXOne;
    case SDL_GAMEPAD_TYPE_PS3:
      return PadType::kPS3;
    case SDL_GAMEPAD_TYPE_PS4:
      return PadType::kPS4;
    case SDL_GAMEPAD_TYPE_PS5:
      return PadType::kPS5;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      return PadType::kSwitchPro;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return PadType::kSwitchJoyCon;
    default:
      return PadType::kUnknown;
  }
}

i32 GetXInputSlot([[maybe_unused]] SDL_Gamepad* gamepad) {
#if REX_PLATFORM_WIN32
  constexpr i32 kXInputSlotCount = 4;
  const char* path = SDL_GetGamepadPath(gamepad);
  if (path && std::string_view(path).starts_with("XInput#")) {
    const int index = SDL_GetGamepadPlayerIndex(gamepad);
    if (index >= 0 && index < kXInputSlotCount) {
      return index;
    }
  }
#endif
  return -1;
}

}  // namespace

struct SDL3InputDriver::State {
  struct Controller {
    SDL_Gamepad* sdl = nullptr;
    PadDeviceID id = kInvalidPadDeviceID;
    PadState state;
    u16 presses = 0;
    i32 xinput_slot = -1;
  };

  IDriverContext* context = nullptr;
  std::atomic<u64> revision{1};
  std::atomic<bool> running{false};
  std::atomic<bool> pump_queued{false};
  std::atomic<size_t> unflushed{0};

  std::mutex event_mutex;
  std::vector<SDL_Event> pending;

  std::mutex mutex;
  std::vector<Controller> controllers;
  u64 next_id = 1;
  int open_retries = 0;  // left for the pads present now; guarded by mutex
  // Set when the controllers must be compared with SDL's list at the next drain.
  std::atomic<bool> reconcile_due{false};
  // SDL_GetTicks of the next try to open a pad that failed, 0 for none.
  std::atomic<u64> retry_at_ms{0};

  std::atomic<bool> events_up{false};
  std::atomic<bool> gamepad_up{false};

  // True when SDL's event loop no longer reads the joysticks (SDL_HINT_AUTO_UPDATE_JOYSTICKS is
  // "0"): the loop then does not wake the UI thread every millisecond while a pad is open. Written
  // once on the UI thread before the first pad can be opened.
  std::atomic<bool> on_demand{false};
  JoystickUpdateGate update_gate;
  // Declared last: joined first when the state goes away.
  std::jthread idle_update;

  static bool EventWatch(void* userdata, SDL_Event* event);
  void HandleEvent(const SDL_Event& event);
  std::unique_lock<std::mutex> DrainAndLock();
  void ProcessEventLocked(const SDL_Event& event);
  void OnJoystickAddedLocked(const SDL_Event& event);
  void OnGamepadAddedLocked(const SDL_Event& event);
  void OnGamepadRemovedLocked(const SDL_Event& event);
  bool OpenLocked(SDL_JoystickID instance);
  void ReconcileLocked();
  void OnAxisLocked(const SDL_Event& event);
  void OnButtonLocked(const SDL_Event& event);
  Controller* FindByInstance(SDL_JoystickID instance);
  Controller* FindByID(PadDeviceID id);
  void RefreshJoysticks(const std::shared_ptr<State>& self);
  void StartIdleUpdate();
  void StopIdleUpdate();
};

bool SDL3InputDriver::State::EventWatch(void* userdata, SDL_Event* event) {
  if (!userdata || !event) {
    return false;
  }
  const auto type = event->type;
  if (type < SDL_EVENT_JOYSTICK_AXIS_MOTION || type >= SDL_EVENT_FINGER_DOWN) {
    return false;
  }
  static_cast<State*>(userdata)->HandleEvent(*event);
  return false;
}

void SDL3InputDriver::State::HandleEvent(const SDL_Event& event) {
  // SDL's queue is never polled and can reach 3.5 MB, so flush it every 64 events.
  if (++unflushed > kMaxEventsBeforeFlush) {
    SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
    unflushed = 0;
  }
  {
    std::lock_guard<std::mutex> guard(event_mutex);
    pending.push_back(event);
  }
  // After the push, so whoever sees the new revision also finds the event when it enumerates.
  if (IsDeviceEvent(event.type)) {
    ++revision;
  }
}

std::unique_lock<std::mutex> SDL3InputDriver::State::DrainAndLock() {
  std::vector<SDL_Event> events;
  {
    std::lock_guard<std::mutex> guard(event_mutex);
    events.swap(pending);
  }
  std::unique_lock<std::mutex> guard(mutex);
  bool devices_changed = false;
  for (const SDL_Event& event : events) {
    devices_changed |= IsDeviceEvent(event.type);
    ProcessEventLocked(event);
  }
  if (devices_changed) {
    open_retries = kOpenRetries;
  }
  if (reconcile_due.exchange(false) || devices_changed) {
    ReconcileLocked();
  }
  return guard;
}

// The events say what changed; SDL's list says what is there. An event can name a pad that is gone
// again by the time it is handled, a removal can come without GAMEPAD_REMOVED (SDL sends none when
// it can no longer tell that the device was a gamepad) and an open can fail, so after any change the
// controllers are matched against the list. SDL leaves ignored devices out of it.
void SDL3InputDriver::State::ReconcileLocked() {
  if (!gamepad_up) {
    return;
  }
  std::erase_if(controllers, [](const Controller& controller) {
    if (SDL_GamepadConnected(controller.sdl)) {
      return false;
    }
    REXHID_INFO("SDL: closing a gamepad that is no longer connected");
    SDL_CloseGamepad(controller.sdl);
    return true;
  });
  bool failed = false;
  int count = 0;
  if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
    for (int i = 0; i < count; ++i) {
      failed |= !OpenLocked(ids[i]);
    }
    SDL_free(ids);
  }
  if (failed && open_retries > 0) {
    --open_retries;
    retry_at_ms = SDL_GetTicks() + kOpenRetryMs;
  } else {
    retry_at_ms = 0;
  }
}

void SDL3InputDriver::State::ProcessEventLocked(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_JOYSTICK_ADDED:
      OnJoystickAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      OnGamepadAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      OnGamepadRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      OnAxisLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      OnButtonLocked(event);
      break;
    default:
      break;
  }
}

void SDL3InputDriver::State::OnJoystickAddedLocked(const SDL_Event& event) {
  const SDL_JoystickID id = event.jdevice.which;
  const char* name = SDL_GetJoystickNameForID(id);
  const bool is_gamepad = SDL_IsGamepad(id);
  REXHID_DEBUG("SDL JoystickAdded: \"{}\", VendorID(0x{:04X}), ProductID(0x{:04X}), mapped({})",
               name ? name : "?", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id),
               is_gamepad);
  if (!is_gamepad) {
    REXHID_WARN(
        "SDL JoystickAdded: \"{}\" has no gamepad mapping, so it will not be usable. Add "
        "one to the file named by hid.sdl.mappings_file.",
        name ? name : "?");
  }
}

void SDL3InputDriver::State::OnGamepadAddedLocked(const SDL_Event& event) {
  OpenLocked(event.gdevice.which);
}

// Opens a pad once: SDL or the application can announce the same instance twice, and a second entry
// would outlive the removal. False when the open failed.
bool SDL3InputDriver::State::OpenLocked(SDL_JoystickID instance) {
  if (FindByInstance(instance)) {
    return true;
  }
  SDL_Gamepad* gamepad = SDL_OpenGamepad(instance);
  if (!gamepad) {
    REXHID_WARN("SDL: cannot open gamepad: {}", SDL_GetError());
    return false;
  }
  Controller controller;
  controller.sdl = gamepad;
  controller.id = PadDeviceID{next_id++};
  controller.xinput_slot = GetXInputSlot(gamepad);
  REXHID_INFO("SDL GamepadAdded: \"{}\", instance {}, VendorID(0x{:04X}), ProductID(0x{:04X}), slot {}",
              SDL_GetGamepadName(gamepad), instance, SDL_GetGamepadVendor(gamepad),
              SDL_GetGamepadProduct(gamepad), controller.xinput_slot);
  if (controller.xinput_slot < 0 && SDL_GetGamepadPlayerIndex(gamepad) < 0) {
    i32 free_index = 0;
    while (std::ranges::any_of(controllers, [free_index](const Controller& other) {
      return SDL_GetGamepadPlayerIndex(other.sdl) == free_index;
    })) {
      ++free_index;
    }
    SDL_SetGamepadPlayerIndex(gamepad, free_index);
  }
  controllers.push_back(controller);
  return true;
}

void SDL3InputDriver::State::OnGamepadRemovedLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gdevice.which);
  if (!controller) {
    REXHID_WARN("SDL GamepadRemoved: ignored, instance {} not in use.", event.gdevice.which);
    return;
  }
  REXHID_INFO("SDL GamepadRemoved: instance {}", event.gdevice.which);
  SDL_CloseGamepad(controller->sdl);
  controllers.erase(controllers.begin() + (controller - controllers.data()));
}

void SDL3InputDriver::State::OnAxisLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gaxis.which);
  if (!controller) {
    return;
  }
  PadState& pad = controller->state;
  switch (event.gaxis.axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
      pad.thumb_lx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFTY:
      pad.thumb_ly = static_cast<i16>(~event.gaxis.value);
      break;
    case SDL_GAMEPAD_AXIS_RIGHTX:
      pad.thumb_rx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTY:
      pad.thumb_ry = static_cast<i16>(~event.gaxis.value);
      break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
      pad.left_trigger = static_cast<u8>(event.gaxis.value >> 7);
      break;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      pad.right_trigger = static_cast<u8>(event.gaxis.value >> 7);
      break;
    default:
      break;
  }
}

void SDL3InputDriver::State::OnButtonLocked(const SDL_Event& event) {
  static constexpr std::array<u16, 21> kButtonLookup = {
      kPadA,
      kPadB,
      kPadX,
      kPadY,
      kPadBack,
      kPadGuide,
      kPadStart,
      kPadLeftThumb,
      kPadRightThumb,
      kPadLeftShoulder,
      kPadRightShoulder,
      kPadDPadUp,
      kPadDPadDown,
      kPadDPadLeft,
      kPadDPadRight,
      kPadGuide,
      kPadY,
      kPadB,
      kPadX,
      kPadA,
      kPadGuide,
  };
  static_assert(SDL_GAMEPAD_BUTTON_SOUTH == 0);
  static_assert(SDL_GAMEPAD_BUTTON_DPAD_RIGHT == 14);

  Controller* controller = FindByInstance(event.gbutton.which);
  if (!controller || event.gbutton.button >= kButtonLookup.size()) {
    return;
  }
  const u16 bit = kButtonLookup[event.gbutton.button];
  if (event.gbutton.down) {
    controller->state.buttons = static_cast<u16>(controller->state.buttons | bit);
    controller->presses = static_cast<u16>(controller->presses | bit);
  } else {
    controller->state.buttons = static_cast<u16>(controller->state.buttons & ~bit);
  }
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByInstance(
    SDL_JoystickID instance) {
  for (Controller& controller : controllers) {
    if (SDL_GetJoystickID(SDL_GetGamepadJoystick(controller.sdl)) == instance) {
      return &controller;
    }
  }
  return nullptr;
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByID(PadDeviceID id) {
  for (Controller& controller : controllers) {
    if (controller.id == id) {
      return &controller;
    }
  }
  return nullptr;
}

// Brings the pads up to date before a call reads them: on the calling thread when SDL's own update
// is off (on_demand), by the UI thread's SDL_PumpEvents otherwise. In the first case SDL pushes the
// resulting events through HandleEvent, which only buffers them, and DrainAndLock applies them, so
// the state read right after is current. SDL_UpdateJoysticks may be called from any thread: the
// pinned SDL 3.4.20 documents it so in SDL_joystick.h (\threadsafety) and the function takes SDL's
// joystick lock.
void SDL3InputDriver::State::RefreshJoysticks(const std::shared_ptr<State>& self) {
  if (!on_demand) {
    // The input system calls drivers while holding its state mutex. Queue the fallback pump so
    // this call can't wait for a UI thread that is itself reading input.
    if (running && events_up && !pump_queued.exchange(true)) {
      context->PostToUIThread([self] {
        if (self->running && self->events_up) {
          SDL_PumpEvents();
        }
        self->pump_queued = false;
      });
    }
    return;
  }
  if (running && gamepad_up &&
      update_gate.TryBegin(SDL_GetTicksNS() + 1, JoystickUpdateGate::kGuestMinGapNs)) {
    SDL_UpdateJoysticks();
  }
}

// Hot-plug needs somebody to read the joysticks while the guest is not asking: with no pad open
// nothing reads a pad's state, and SDL only notices a new pad inside that read. Slower than the 3 s
// SDL's own loop used with no pad open; while the guest reads pads every frame this finds a recent
// read and does nothing. It also keeps arrival, removal and the rumble expiry running while the
// window has no focus.
void SDL3InputDriver::State::StartIdleUpdate() {
  idle_update = std::jthread([this](const std::stop_token& stop) {
    std::mutex idle_mutex;
    std::condition_variable_any idle_wake;
    std::unique_lock lock(idle_mutex);
    while (!stop.stop_requested()) {
      idle_wake.wait_for(lock, stop, std::chrono::milliseconds(JoystickUpdateGate::kIdleTimerMs),
                         [] { return false; });
      if (stop.stop_requested()) {
        break;
      }
      if (update_gate.TryBegin(SDL_GetTicksNS() + 1, JoystickUpdateGate::kIdleMaxAgeNs)) {
        SDL_UpdateJoysticks();
      }
    }
  });
}

void SDL3InputDriver::State::StopIdleUpdate() {
  if (idle_update.joinable()) {
    idle_update.request_stop();
    idle_update.join();
  }
}

SDL3InputDriver::SDL3InputDriver() : SettingOwner("hid.sdl") {}

std::string_view SDL3InputDriver::GetName() const {
  return "sdl3";
}

Result<void> SDL3InputDriver::Initialize(IDriverContext& context) {
  REX_TRY_VOID(context.GetSettingsRegistry().Register(*this));

  state_ = std::make_shared<State>();
  state_->context = &context;
  state_->running = true;

  std::filesystem::path mappings = mappings_file.Get();
  const Result<void> ran =
      context.RunOnUIThread([state = state_, mappings = std::move(mappings)]() {
        if (!state->running) {
          return;
        }
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
          REXHID_ERROR("SDL: failed to init events subsystem: {}", SDL_GetError());
          return;
        }
        state->events_up = true;
        state->pending.reserve(64);
        SDL_AddEventWatch(&State::EventWatch, state.get());

        // SDL's event loop reads the joysticks itself, and while any pad is open it wakes the UI
        // thread every millisecond to do it, all session long. Only the guest reads pad state, and
        // it does so once a frame from its own thread, so the driver reads them on demand
        // (RefreshJoysticks) and the UI thread sleeps until a window event. The environment
        // variable SDL_AUTO_UPDATE_JOYSTICKS outranks this call (SDL's rule for hints), so setting
        // it to 1 brings the old behaviour back for a comparison. macOS keeps the UI thread's
        // read: its joystick drivers are serviced by the thread that started SDL.
#if REX_PLATFORM_WIN32 || REX_PLATFORM_LINUX
        SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
#endif
        state->on_demand = !SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true);

        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
          REXHID_ERROR("SDL: failed to init gamepad subsystem: {}", SDL_GetError());
          return;
        }
        state->gamepad_up = true;
        // Pads that were there already, in case someone else had started the gamepad layer. No
        // event comes for those, so the retries for a failed open are armed here as well.
        {
          std::lock_guard<std::mutex> guard(state->mutex);
          state->open_retries = kOpenRetries;
        }
        state->reconcile_due = true;
        ++state->revision;

        if (!mappings.empty()) {
          const std::filesystem::path path =
              mappings.is_relative() ? rex::platform::GetExecutableFolder() / mappings : mappings;
          // SDL reads file names as UTF-8.
          const std::string file_name = rex::string::PathToUTF8(path);
          std::error_code exists_ec;
          if (!std::filesystem::exists(path, exists_ec)) {
            REXHID_WARN("SDL GameControllerDB: file '{}' does not exist{}.", file_name,
                        exists_ec ? ", " + exists_ec.message() : std::string());
          } else {
            const int count = SDL_AddGamepadMappingsFromFile(file_name.c_str());
            if (count < 0) {
              REXHID_ERROR("SDL GameControllerDB: error loading file '{}': {}.", file_name,
                           SDL_GetError());
            } else {
              REXHID_INFO("SDL GameControllerDB: loaded {} mappings.", count);
            }
          }
        }
        REXHID_INFO("SDL input driver initialized (joystick reads: {})",
                    state->on_demand ? "by the guest's calls" : "by SDL's event loop");
      });
  if (!ran) {
    state_->running = false;
    state_.reset();
    context.GetSettingsRegistry().Unregister(*this);
    return ran;
  }
  if (state_->on_demand && state_->gamepad_up) {
    state_->StartIdleUpdate();
  }
  return {};
}

void SDL3InputDriver::Shutdown() {
  if (!state_) {
    return;
  }
  state_->running = false;
  state_->StopIdleUpdate();
  state_->context->GetSettingsRegistry().Unregister(*this);
  std::shared_ptr<State> state = std::move(state_);
  const Result<void> ran = state->context->RunOnUIThread([state]() {
    {
      std::lock_guard<std::mutex> guard(state->mutex);
      for (State::Controller& controller : state->controllers) {
        SDL_CloseGamepad(controller.sdl);
      }
      state->controllers.clear();
    }
    if (state->gamepad_up) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      state->gamepad_up = false;
    }
    if (state->events_up) {
      SDL_RemoveEventWatch(&State::EventWatch, state.get());
      SDL_QuitSubSystem(SDL_INIT_EVENTS);
      state->events_up = false;
    }
  });
  if (!ran) {
    REXHID_WARN("SDL input was not stopped, {}", ran.error().message);
  }
}

u64 SDL3InputDriver::GetDeviceRevision() const {
  if (!state_) {
    return 0;
  }
  state_->RefreshJoysticks(state_);
  // A retry is due: move the revision so the pads are enumerated, which makes the try.
  u64 retry_at = state_->retry_at_ms.load(std::memory_order_relaxed);
  if (retry_at != 0 && SDL_GetTicks() >= retry_at &&
      state_->retry_at_ms.compare_exchange_strong(retry_at, 0)) {
    state_->reconcile_due = true;
    ++state_->revision;
  }
  return state_->revision.load();
}

void SDL3InputDriver::EnumerateDevices(std::vector<PadDevice>& out) {
  out.clear();
  if (!state_ || !state_->gamepad_up) {
    return;
  }
  state_->RefreshJoysticks(state_);
  auto guard = state_->DrainAndLock();
  for (const State::Controller& controller : state_->controllers) {
    SDL_Gamepad* sdl = controller.sdl;
    PadDevice device;
    device.id = controller.id;
    const char* name = SDL_GetGamepadName(sdl);
    device.name = name ? name : "";
    device.info.type = ToPadType(SDL_GetGamepadType(sdl));
    device.info.vendor = SDL_GetGamepadVendor(sdl);
    device.info.product = SDL_GetGamepadProduct(sdl);
    device.identity.xinput_slot = controller.xinput_slot;
    device.identity.vendor = device.info.vendor;
    device.identity.product = device.info.product;
    const char* serial = SDL_GetGamepadSerial(sdl);
    device.identity.serial = serial ? serial : "";
    out.push_back(std::move(device));
  }
}

Result<PadState> SDL3InputDriver::GetDeviceState(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->RefreshJoysticks(state_);
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }
  return controller->state;
}

u16 SDL3InputDriver::TakeDevicePresses(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return 0;
  }
  auto guard = state_->DrainAndLock();
  State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return 0;
  }
  return std::exchange(controller->presses, u16{0});
}

Result<PadCapabilities> SDL3InputDriver::GetDeviceCapabilities(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->RefreshJoysticks(state_);
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }

  SDL_Gamepad* sdl = controller->sdl;
  SDL_Joystick* joystick = SDL_GetGamepadJoystick(sdl);
  u16 flags = 0;
  if (SDL_GetJoystickConnectionState(joystick) == SDL_JOYSTICK_CONNECTION_WIRELESS) {
    flags |= kCapsWireless;
  } else {
    const SDL_PowerState power = SDL_GetJoystickPowerInfo(joystick, nullptr);
    if (power == SDL_POWERSTATE_ON_BATTERY || power == SDL_POWERSTATE_CHARGING ||
        power == SDL_POWERSTATE_CHARGED) {
      flags |= kCapsWireless;
    }
  }
  static constexpr std::array<SDL_GamepadButton, 6> kNavButtons = {
      SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,      SDL_GAMEPAD_BUTTON_DPAD_UP,
      SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  };
  for (SDL_GamepadButton button : kNavButtons) {
    if (!SDL_GamepadHasButton(sdl, button)) {
      flags |= kCapsNoNavigation;
      break;
    }
  }

  PadCapabilities caps;
  caps.subtype = GamepadSubtype(sdl);
  caps.flags = flags;
  caps.supported.buttons = kSupportedButtons;
  caps.supported.left_trigger = 0xFF;
  caps.supported.right_trigger = 0xFF;
  caps.supported.thumb_lx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ly = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_rx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ry = static_cast<i16>(0xFFFFu);
  caps.motors.left_motor = 0xFFFF;
  caps.motors.right_motor = 0xFFFF;
  return caps;
}

Result<void> SDL3InputDriver::SetDeviceVibration(PadDeviceID id, const PadVibration& vibration) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->RefreshJoysticks(state_);
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }
  if (!SDL_RumbleGamepad(controller->sdl, vibration.left_motor, vibration.right_motor,
                         kRumbleDurationMs)) {
    return Err(ErrorCategory::kPlatform, "the pad refused the vibration");
  }
  return {};
}

Result<void> SDL3InputProvider::Connect(IInterfaceFactory&) {
  rex::memory::SetTagName(rex::hid::kHID, "HID");
  return {};
}

namespace {

std::unique_ptr<IDriver> CreateSDL3() {
  return std::make_unique<SDL3InputDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kInput, "sdl3", {}, &CreateSDL3}};

}  // namespace

std::span<const DriverRegistration> SDL3InputProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::hid::sdl3

REX_DECLARE_MODULE(rex::hid::sdl3::SDL3InputProvider)
