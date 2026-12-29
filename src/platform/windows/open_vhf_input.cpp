// SPDX-License-Identifier: GPL-3.0-only
// clang-format off
#include <winsock2.h>
#include <windows.h>
// clang-format on

#include "open_vhf_input.h"

#include "open_vhf_device.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace platf {
  using namespace std::chrono_literals;

  namespace {
    using lvg::profile;
    constexpr std::array profiles {
      std::pair {"xone"sv, profile::xbox_one},
      std::pair {"xseries"sv, profile::xbox_series},
      std::pair {"ds4"sv, profile::dualshock_4},
      std::pair {"ds5"sv, profile::dualsense},
      std::pair {"switch"sv, profile::switch_pro},
    };

    static_assert(MAX_GAMEPADS <= lvg::k_max_controllers);
    static_assert(A == lvg::south && B == lvg::east && X == lvg::west && Y == lvg::north);
    static_assert(DPAD_UP == lvg::dpad_up && DPAD_DOWN == lvg::dpad_down && DPAD_LEFT == lvg::dpad_left && DPAD_RIGHT == lvg::dpad_right);
    static_assert(START == lvg::start && BACK == lvg::back && HOME == lvg::home);
    static_assert(LEFT_STICK == lvg::left_stick && RIGHT_STICK == lvg::right_stick);
    static_assert(LEFT_BUTTON == lvg::left_shoulder && RIGHT_BUTTON == lvg::right_shoulder);
    static_assert(PADDLE1 == lvg::paddle_1 && PADDLE2 == lvg::paddle_2 && PADDLE3 == lvg::paddle_3 && PADDLE4 == lvg::paddle_4);
    static_assert(TOUCHPAD_BUTTON == lvg::touchpad && MISC_BUTTON == lvg::misc);

    bool playstation(profile model) {
      return model == profile::dualshock_4 || model == profile::dualsense;
    }

    bool has_motion(profile model) {
      return playstation(model) || model == profile::switch_pro;
    }

    std::optional<profile> choose_profile(lvg::profile_mask_t available, std::string_view name, const gamepad_arrival_t &arrival = {}) {
      auto offers = [available](profile model) {
        return (available & lvg::profile_bit(model)) != 0;
      };
      if (name != "auto") {
        for (const auto &[label, model] : profiles) {
          if (name == label && offers(model)) {
            return model;
          }
        }
        return std::nullopt;
      }

      // Prefer an explicitly negotiated model only within its matching family.
      if (arrival.type == LI_CTYPE_XBOX) {
        if (arrival.model == gamepad_model_t::xbox_series && offers(profile::xbox_series)) {
          return profile::xbox_series;
        }
        if (arrival.model == gamepad_model_t::xbox_one && offers(profile::xbox_one)) {
          return profile::xbox_one;
        }
      }
      if (arrival.type == LI_CTYPE_PS && arrival.model == gamepad_model_t::dualshock4 && offers(profile::dualshock_4)) {
        return profile::dualshock_4;
      }
      if (arrival.type == LI_CTYPE_NINTENDO && offers(profile::switch_pro)) {
        return profile::switch_pro;
      }
      if (arrival.type == LI_CTYPE_PS || (arrival.type == LI_CTYPE_UNKNOWN && ((config::input.motion_as_ds4 && (arrival.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) || (config::input.touchpad_as_ds4 && (arrival.capabilities & LI_CCAP_TOUCHPAD))))) {
        for (const auto model : {profile::dualsense, profile::dualshock_4}) {
          if (offers(model)) {
            return model;
          }
        }
      }
      for (const auto &[label, model] : profiles) {
        if (offers(model)) {
          return model;
        }
      }
      return std::nullopt;
    }

    template<class Request>
    Request request_for(int index) {
      Request request {};
      request.header = {sizeof(Request), lvg::k_protocol_version, 0};
      request.controller_id = static_cast<std::uint32_t>(index);
      return request;
    }

    template<class Payload>
    std::optional<Payload> payload_of(const lvg::feedback_event &event) {
      if (event.payload_size != sizeof(Payload)) {
        return std::nullopt;
      }
      Payload payload {};
      std::memcpy(&payload, event.payload, sizeof(payload));
      return payload;
    }

    /** @brief Feedback routing snapshot, safe to use after releasing the SDK lock. */
    struct feedback_target_t {
      std::optional<profile> model;
      feedback_queue_t queue;
      std::uint8_t client_index = 0;
      std::uint16_t capabilities = 0;

      void request_motion() const {
        if (queue && model && has_motion(*model)) {
          if (capabilities & LI_CCAP_ACCEL) {
            queue->raise(gamepad_feedback_msg_t::make_motion_event_state(client_index, LI_MOTION_TYPE_ACCEL, 100));
          }
          if (capabilities & LI_CCAP_GYRO) {
            queue->raise(gamepad_feedback_msg_t::make_motion_event_state(client_index, LI_MOTION_TYPE_GYRO, 100));
          }
        }
      }

      void feedback(const lvg::feedback_event &event) const {
        if (!queue) {
          return;
        }
        const auto id = client_index;
        if (event.type == lvg::feedback_type::xbox_rumble) {
          if (auto output = payload_of<lvg::xbox_rumble_feedback>(event)) {
            queue->raise(gamepad_feedback_msg_t::make_rumble(id, output->low_frequency, output->high_frequency));
            queue->raise(gamepad_feedback_msg_t::make_rumble_triggers(id, output->left_trigger, output->right_trigger));
          }
        } else if (event.type == lvg::feedback_type::playstation_output) {
          if (auto output = payload_of<lvg::playstation_output_feedback>(event)) {
            queue->raise(gamepad_feedback_msg_t::make_rumble(id, output->low_frequency, output->high_frequency));
            if (output->valid & lvg::ps_output_lightbar_valid) {
              queue->raise(gamepad_feedback_msg_t::make_rgb_led(id, output->red, output->green, output->blue));
            }
            if (output->valid & lvg::ps_output_triggers_valid) {
              std::array<std::uint8_t, 10> left {}, right {};
              std::copy_n(output->left_trigger.parameters, left.size(), left.begin());
              std::copy_n(output->right_trigger.parameters, right.size(), right.begin());
              // Sunshine transports the DualSense output report's right and left enable bits.
              constexpr std::uint8_t both_triggers = 0x04 | 0x08;
              queue->raise(gamepad_feedback_msg_t::make_adaptive_triggers(id, both_triggers, output->left_trigger.mode, output->right_trigger.mode, left, right));
            }
          }
        } else if (event.type == lvg::feedback_type::generic_rumble || event.type == lvg::feedback_type::generic_rumble_rgb) {
          if (auto output = payload_of<lvg::generic_rumble_rgb_feedback>(event)) {
            queue->raise(gamepad_feedback_msg_t::make_rumble(id, output->low_frequency, output->high_frequency));
            if (event.type == lvg::feedback_type::generic_rumble_rgb) {
              queue->raise(gamepad_feedback_msg_t::make_rgb_led(id, output->red, output->green, output->blue));
            }
          }
        }
      }
    };

    using recovery_clock_t = std::chrono::steady_clock;  ///< Monotonic time for device recovery.

    /** @brief Logical state survives a device reset independently of the child handle. */
    struct slot_t: feedback_target_t {
      std::array<std::optional<std::uint32_t>, 2> contacts {};  ///< Active client pointer IDs.
      std::array<lvg::touch_state_request, 2> touches {};  ///< Last position per active pointer.
      std::optional<lvg::input_state_request> input;  ///< Most recent buttons and axes.
      std::optional<lvg::battery_state_request> battery;  ///< Last battery sample.
      bool recovering = false;  ///< Defer submissions until the child is available.
      bool release_first = false;  ///< Clean up the previous child before creating a replacement.
      bool retiring = false;  ///< Pending release, no longer a logical input destination.
      recovery_clock_t::time_point next {};  ///< Earliest time for the next SDK attempt.
      unsigned failures = 0;  ///< Consecutive unsuccessful recovery attempts.

      /** @brief Limit retries after device removal without sleeping under the SDK lock. */
      void defer(recovery_clock_t::time_point now) {
        if (failures < 6) {
          next = now + 25ms * (1 << failures++);
        } else {
          if (failures == 6) {
            BOOST_LOG(warning) << "Open VHF recovery delayed, retrying at 5 second intervals";
            ++failures;
          }
          next = now + 5s;
        }
      }
    };

    /** @brief Errors invalidating every child on the shared handle. */
    bool disconnected(DWORD error) {
      return error == ERROR_INVALID_HANDLE || error == ERROR_DEVICE_NOT_CONNECTED || error == ERROR_FILE_NOT_FOUND;
    }

    bool valid_index(int index) {
      return index >= 0 && index < MAX_GAMEPADS;
    }
  }  // namespace

  /** @brief All SDK access is serialized, including reconnection of shared slots. */
  struct open_vhf_input_t::implementation_t {
    std::mutex mutex;  ///< Protects the device and slot state.
    std::condition_variable_any wake;  ///< Wait without polling when all slots are empty.
    std::unique_ptr<open_vhf_device_t> client;  ///< Serialized transport.
    std::array<slot_t, MAX_GAMEPADS> slots {};  ///< Driver and logical slot state.
    bool manual;  ///< The test clock drives service explicitly.
    std::jthread feedback_thread;  ///< Destroy first to join before releasing other members.

    /** @brief Take ownership of a single client. */
    implementation_t(std::unique_ptr<open_vhf_device_t> device, bool manual):
        client {std::move(device)},
        manual {manual} {}

    /** @brief Check logical ownership under the lock, independently of recovery. */
    bool owns(int index) const {
      return valid_index(index) && slots[index].model && !slots[index].retiring;
    }

    /** @brief Open a new handle only when required. */
    bool connect() {
      return client->connected() || client->connect() == ERROR_SUCCESS;
    }

    /** @brief Close a failed shared handle once and replay all surviving slots. */
    void disconnect() {
      client->close();
      for (auto &slot : slots) {
        if (slot.retiring) {
          slot = {};
        } else if (slot.model) {
          slot.recovering = true;
          slot.release_first = false;
        }
      }
    }

    /** @brief Classify ordinary input and feedback failures without retrying in the caller. */
    void observe(slot_t &slot, DWORD status) {
      if (disconnected(status)) {
        disconnect();
      } else if (status == ERROR_ACCESS_DENIED || status == ERROR_DEVICE_REMOVED || status == ERROR_NOT_FOUND || status == ERROR_NOT_READY || status == ERROR_BUSY) {
        slot.recovering = true;
        slot.release_first = status != ERROR_NOT_FOUND && status != ERROR_ACCESS_DENIED;
      }
    }

    /** @brief Reopen a stuck device only when no working sibling would be lost. */
    bool stale(const slot_t &slot, DWORD status) const {
      if (disconnected(status)) {
        return true;
      }
      return status == ERROR_NOT_READY && slot.failures >= 2 &&
             std::none_of(slots.begin(), slots.end(), [](const auto &s) {
               return s.model && !s.retiring && !s.recovering;
             });
    }

    /** @brief Retry destruction without confusing a pending release with a newly assigned slot. */
    bool release(int index) {
      auto &slot = slots[index];
      const auto status = client->destroy_controller(index);
      if (stale(slot, status)) {
        disconnect();
        return false;
      }
      if (status != ERROR_SUCCESS && status != ERROR_NOT_FOUND && status != ERROR_ACCESS_DENIED && status != ERROR_DEVICE_REMOVED) {
        return false;
      }
      slot.release_first = false;
      if (slot.retiring) {
        slot = {};
      }
      return true;
    }

    /** @brief Recreate a retired child and restore persistent input, never stale gyro samples. */
    bool restore(int index) {
      auto &slot = slots[index];
      if (!connect() || (slot.release_first && !release(index))) {
        return false;
      }
      const auto status = client->create_controller(index, *slot.model);
      if (status != ERROR_SUCCESS) {
        if (stale(slot, status)) {
          disconnect();
        }
        return false;
      }
      slot.recovering = false;
      if (slot.input) {
        const auto result = client->submit_input_state(*slot.input);
        observe(slot, result);
        if (result != ERROR_SUCCESS && !slot.recovering) {
          slot.recovering = true;
          slot.release_first = true;
        }
      }
      if (!slot.recovering && slot.battery) {
        observe(slot, client->submit_battery_state(*slot.battery));
      }
      for (std::size_t i = 0; !slot.recovering && i < slot.contacts.size(); ++i) {
        if (slot.contacts[i]) {
          auto down = slot.touches[i];
          down.event_type = static_cast<std::uint8_t>(lvg::touch_event::down);
          observe(slot, client->submit_touch_state(down));
        }
      }
      if (!slot.recovering) {
        slot.next = {};
        slot.failures = 0;
      }
      return !slot.recovering;
    }

    /** @brief Handle one due attempt per slot per pass. Route output outside the driver lock. */
    void service(recovery_clock_t::time_point now) {
      for (int index = 0; index < MAX_GAMEPADS; ++index) {
        feedback_target_t target;
        lvg::feedback_event event {};
        bool restored = false;
        {
          std::lock_guard lock {mutex};
          auto &slot = slots[index];
          if (!slot.model || now < slot.next) {
            continue;
          }
          if (slot.retiring) {
            if (!release(index) && slot.retiring) {
              slot.defer(now);
            }
            continue;
          }
          if (slot.recovering) {
            if (!restore(index)) {
              slot.defer(now);
              continue;
            }
            restored = true;
          } else {
            const auto result = client->poll_feedback(index, &event);
            if (result != ERROR_SUCCESS) {
              observe(slot, result);
              continue;
            }
          }
          target = slot;
        }
        if (restored) {
          target.request_motion();
        } else {
          target.feedback(event);
        }
      }
    }

    /** @brief Sleep indefinitely while idle. A stop request also wakes this wait. */
    void feedback_loop(std::stop_token stop) {
      while (!stop.stop_requested()) {
        {
          std::unique_lock lock {mutex};
          if (!wake.wait(lock, stop, [this] {
                return std::any_of(slots.begin(), slots.end(), [](const auto &slot) {
                  return slot.model.has_value();
                });
              })) {
            return;
          }
        }
        service(recovery_clock_t::now());
        std::this_thread::sleep_for(8ms);
      }
    }
  };

  open_vhf_input_t::open_vhf_input_t():
      implementation {std::make_unique<implementation_t>(std::make_unique<open_vhf_device_t>(), false)} {}

#ifdef SUNSHINE_TESTS
  open_vhf_input_t::open_vhf_input_t(std::unique_ptr<open_vhf_device_t> device, bool manual):
      implementation {std::make_unique<implementation_t>(std::move(device), manual)} {}

  void open_vhf_input_t::service_for_testing(recovery_clock_t::time_point now) {
    implementation->service(now);
  }
#endif
  open_vhf_input_t::~open_vhf_input_t() = default;

  bool open_vhf_input_t::available(std::string_view name) {
    std::lock_guard lock {implementation->mutex};
    const auto &slots = implementation->slots;
    const auto idle = std::none_of(slots.begin(), slots.end(), [](const auto &slot) {
      return slot.model.has_value();
    });
    if (!idle && std::none_of(slots.begin(), slots.end(), [](const auto &slot) {
          return slot.model && !slot.retiring && !slot.recovering;
        })) {
      return false;
    }
    const auto supported = implementation->connect() && choose_profile(implementation->client->available_profiles(), name).has_value();
    if (idle) {
      implementation->client->close();
    }
    return supported;
  }

  bool open_vhf_input_t::allocate(const gamepad_id_t &id, const gamepad_arrival_t &arrival, const feedback_queue_t &queue) {
    const auto index = id.globalIndex;
    if (!valid_index(index)) {
      return false;
    }
    std::lock_guard lock {implementation->mutex};
    auto &slot = implementation->slots[index];
    if (slot.model || !implementation->connect()) {
      return false;
    }
    auto &client = *implementation->client;
    const auto model = choose_profile(client.available_profiles(), config::input.gamepad, arrival);
    const auto close_if_idle = [&] {
      if (std::none_of(implementation->slots.begin(), implementation->slots.end(), [](const auto &s) {
            return s.model.has_value();
          })) {
        client.close();
      }
    };
    if (!model) {
      close_if_idle();
      return false;
    }

    // Start the worker before creating any driver state so thread failure can fall back cleanly.
    if (!implementation->manual && !implementation->feedback_thread.joinable()) {
      try {
        implementation->feedback_thread = std::jthread([state = implementation.get()](std::stop_token stop) {
          state->feedback_loop(stop);
        });
      } catch (const std::exception &error) {
        close_if_idle();
        BOOST_LOG(warning) << "Open VHF feedback worker unavailable: " << error.what();
        return false;
      }
    }
    const auto status = client.create_controller(index, *model);
    if (status != ERROR_SUCCESS) {
      if (disconnected(status)) {
        implementation->disconnect();
      }
      close_if_idle();
      BOOST_LOG(warning) << "Open VHF create failed for slot " << index << ": " << status;
      return false;
    }
    slot.model = model;
    slot.queue = queue;
    slot.client_index = id.clientRelativeIndex;
    slot.capabilities = arrival.capabilities;
    implementation->wake.notify_one();
    slot.request_motion();
    BOOST_LOG(info) << "Open VHF virtual controller allocated at slot " << index;
    return true;
  }

  bool open_vhf_input_t::owns(int index) {
    std::lock_guard lock {implementation->mutex};
    return implementation->owns(index);
  }

  int open_vhf_input_t::rebind(const gamepad_id_t &id, feedback_queue_t queue) {
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(id.globalIndex)) {
      return -1;
    }
    auto &slot = implementation->slots[id.globalIndex];
    slot.queue = std::move(queue);
    slot.client_index = id.clientRelativeIndex;
    slot.request_motion();
    return 0;
  }

  void open_vhf_input_t::destroy(int index) {
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(index)) {
      return;
    }
    auto &slot = implementation->slots[index];
    slot.retiring = true;
    slot.queue.reset();
    slot.next = {};
    slot.failures = 0;
    if (implementation->client->connected() && !implementation->release(index) && slot.retiring) {
      BOOST_LOG(warning) << "Open VHF release pending for slot " << index;
    }
    if (!implementation->client->connected() || std::none_of(implementation->slots.begin(), implementation->slots.end(), [](const auto &s) {
          return s.model && !s.retiring;
        })) {
      // Closing an idle handle also retires any outstanding children.
      implementation->disconnect();
    }
  }

  void open_vhf_input_t::update(int index, const gamepad_state_t &state) {
    auto request = request_for<lvg::input_state_request>(index);
    request.buttons = state.buttonFlags;
    request.left_x = state.lsX;
    request.left_y = state.lsY;
    request.right_x = state.rsX;
    request.right_y = state.rsY;
    request.left_trigger = state.lt;
    request.right_trigger = state.rt;
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(index)) {
      return;
    }
    auto &slot = implementation->slots[index];
    if (playstation(*slot.model) && config::input.ds4_back_as_touchpad_click && (request.buttons & BACK)) {
      request.buttons |= TOUCHPAD_BUTTON;
    }
    slot.input = request;
    if (!slot.recovering) {
      implementation->observe(slot, implementation->client->submit_input_state(request));
    }
  }

  void open_vhf_input_t::touch(const gamepad_touch_t &event) {
    const auto index = event.id.globalIndex;
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(index)) {
      return;
    }
    auto &slot = implementation->slots[index];
    if (!playstation(*slot.model)) {
      return;
    }

    lvg::touch_event type;
    switch (event.eventType) {
      case LI_TOUCH_EVENT_DOWN:
        type = lvg::touch_event::down;
        break;
      case LI_TOUCH_EVENT_UP:
        type = lvg::touch_event::up;
        break;
      case LI_TOUCH_EVENT_MOVE:
        type = lvg::touch_event::move;
        break;
      case LI_TOUCH_EVENT_CANCEL:
        type = lvg::touch_event::cancel;
        break;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        type = lvg::touch_event::cancel_all;
        break;
      default:
        return;
    }
    auto request = request_for<lvg::touch_state_request>(index);
    request.event_type = static_cast<std::uint8_t>(type);
    if (type == lvg::touch_event::cancel_all) {
      slot.contacts = {};
      if (!slot.recovering) {
        implementation->observe(slot, implementation->client->submit_touch_state(request));
      }
      return;
    }
    auto it = std::find(slot.contacts.begin(), slot.contacts.end(), event.pointerId);
    if (it == slot.contacts.end() && type == lvg::touch_event::down) {
      it = std::find(slot.contacts.begin(), slot.contacts.end(), std::nullopt);
    }
    if (it == slot.contacts.end()) {
      return;
    }
    const auto normalized = [](float value) {
      return std::isfinite(value) ? static_cast<std::uint16_t>(std::clamp(value, 0.0f, 1.0f) * 65535.0f) : std::uint16_t {0};
    };
    request.contact_index = static_cast<std::uint8_t>(it - slot.contacts.begin());
    request.x = normalized(event.x);
    request.y = normalized(event.y);
    request.pressure = normalized(event.pressure);
    if (!slot.recovering) {
      const auto status = implementation->client->submit_touch_state(request);
      implementation->observe(slot, status);
      if (status != ERROR_SUCCESS && !slot.recovering) {
        return;
      }
    }
    if (type == lvg::touch_event::up || type == lvg::touch_event::cancel) {
      it->reset();
    } else {
      *it = event.pointerId;
      slot.touches[request.contact_index] = request;
    }
  }

  void open_vhf_input_t::motion(const gamepad_motion_t &event) {
    const auto to_milli = [](float value) {
      const auto scaled = std::isfinite(value) ? static_cast<double>(value) * 1000.0 : 0.0;
      constexpr double minimum = (std::numeric_limits<std::int32_t>::min)();
      constexpr double maximum = (std::numeric_limits<std::int32_t>::max)();
      return static_cast<std::int32_t>(std::clamp(scaled, minimum, maximum));
    };
    const auto index = event.id.globalIndex;
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(index) || !has_motion(*implementation->slots[index].model)) {
      return;
    }
    auto request = request_for<lvg::motion_state_request>(index);
    request.motion_type = event.motionType;
    request.x_milli = to_milli(event.x);
    request.y_milli = to_milli(event.y);
    request.z_milli = to_milli(event.z);
    auto &slot = implementation->slots[index];
    if (!slot.recovering) {
      implementation->observe(slot, implementation->client->submit_motion_state(request));
    }
  }

  void open_vhf_input_t::battery(const gamepad_battery_t &event) {
    const auto index = event.id.globalIndex;
    std::lock_guard lock {implementation->mutex};
    if (!implementation->owns(index) || !has_motion(*implementation->slots[index].model)) {
      return;
    }
    auto request = request_for<lvg::battery_state_request>(index);
    auto state = lvg::battery_state::unknown;
    switch (event.state) {
      case LI_BATTERY_STATE_NOT_PRESENT:
        state = lvg::battery_state::not_present;
        break;
      case LI_BATTERY_STATE_DISCHARGING:
        state = lvg::battery_state::discharging;
        break;
      case LI_BATTERY_STATE_CHARGING:
        state = lvg::battery_state::charging;
        break;
      case LI_BATTERY_STATE_NOT_CHARGING:
        state = lvg::battery_state::not_charging;
        break;
      case LI_BATTERY_STATE_FULL:
        state = lvg::battery_state::full;
        break;
      default:
        break;
    }
    request.flags = static_cast<std::uint8_t>(state);
    request.percent = event.percentage;
    auto &slot = implementation->slots[index];
    slot.battery = request;
    if (!slot.recovering) {
      implementation->observe(slot, implementation->client->submit_battery_state(request));
    }
  }
}  // namespace platf
