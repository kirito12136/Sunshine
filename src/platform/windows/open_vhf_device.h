// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file src/platform/windows/open_vhf_device.h
 * @brief Serialized Open VHF device operations, replaceable for driver-free tests.
 */
#pragma once

// clang-format off
#include <winsock2.h>
#include <libvirtualgamepad/client.h>
// clang-format on

namespace platf {
  /** @brief Thin boundary around one client handle. The adapter owns synchronization. */
  class open_vhf_device_t {
  public:
    virtual ~open_vhf_device_t() = default;

    /** @brief Open and negotiate the control connection. */
    virtual DWORD connect() noexcept {
      return client.connect();
    }

    /** @brief Release the control connection and all its children. */
    virtual void close() noexcept {
      return client.close();
    }

    /** @brief Check whether a handle is open. */
    virtual bool connected() noexcept {
      return client.connected();
    }

    /** @brief Read the negotiated model mask. */
    virtual lvg::profile_mask_t available_profiles() noexcept {
      return client.available_profiles();
    }

    /** @brief Create a child for the specified slot. */
    virtual DWORD create_controller(std::uint32_t index, lvg::profile model) noexcept {
      return client.create_controller(index, model);
    }

    /** @brief Release an owned child. */
    virtual DWORD destroy_controller(std::uint32_t index) noexcept {
      return client.destroy_controller(index);
    }

    /** @brief Send a normalized input report. */
    virtual DWORD submit_input_state(const lvg::input_state_request &request) noexcept {
      return client.submit_input_state(request);
    }

    /** @brief Send a normalized touch report. */
    virtual DWORD submit_touch_state(const lvg::touch_state_request &request) noexcept {
      return client.submit_touch_state(request);
    }

    /** @brief Send a normalized motion report. */
    virtual DWORD submit_motion_state(const lvg::motion_state_request &request) noexcept {
      return client.submit_motion_state(request);
    }

    /** @brief Send a normalized battery report. */
    virtual DWORD submit_battery_state(const lvg::battery_state_request &request) noexcept {
      return client.submit_battery_state(request);
    }

    /** @brief Read one pending feedback event. */
    virtual DWORD poll_feedback(std::uint32_t index, lvg::feedback_event *event) noexcept {
      return client.poll_feedback(index, event);
    }

  private:
    lvg::client client;  ///< One SDK connection for all virtual pads.
  };
}  // namespace platf
