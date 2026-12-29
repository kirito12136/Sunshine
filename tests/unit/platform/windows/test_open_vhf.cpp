// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tests/unit/platform/windows/test_open_vhf.cpp
 * @brief Exercise the production adapter with deterministic device replies.
 */

// test includes
#include "../../../tests_common.h"

#ifdef SUNSHINE_OPEN_VHF
  // standard includes
  #include <array>
  #include <chrono>
  #include <cstring>
  #include <future>
  #include <limits>
  #include <memory>
  #include <utility>

  // local includes
  #include "src/config.h"
  #include "src/globals.h"
  #include "src/platform/windows/open_vhf_device.h"
  #include "src/platform/windows/open_vhf_input.h"

namespace {
  using namespace std::chrono_literals;

  /** @brief A handle with injectable one-shot failures and recorded reports. */
  class fake_device_t final: public platf::open_vhf_device_t {
  public:
    bool opened = false;  ///< Connection state.
    DWORD opening = ERROR_SUCCESS;  ///< Result of opening the device.
    DWORD creating = ERROR_SUCCESS;  ///< Result of the next create.
    DWORD releasing = ERROR_SUCCESS;  ///< Result of the next destroy.
    DWORD reporting = ERROR_SUCCESS;  ///< Result of the next report.
    std::promise<void> first_poll;  ///< Signal the worker lifecycle test.
    bool polled = false;  ///< The single worker reports its first poll once.
    DWORD polling = ERROR_NO_MORE_ITEMS;  ///< Next poll result.
    unsigned connections = 0;  ///< Number of connection attempts.
    unsigned releases = 0;  ///< Number of release attempts.
    unsigned touches = 0;  ///< Touch reports sent.
    std::array<unsigned, platf::MAX_GAMEPADS> creates {};  ///< Creates per slot.
    std::array<lvg::input_state_request, platf::MAX_GAMEPADS> inputs {};  ///< Latest reports.
    lvg::profile_mask_t mask = 0x7c;  ///< All five supported models.
    lvg::profile selected {};  ///< Last requested model.
    lvg::feedback_event feedback {};  ///< Injected driver event.
    lvg::touch_state_request touch {};  ///< Most recent touch.
    lvg::motion_state_request motion {};  ///< Most recent sensor report.
    lvg::battery_state_request battery {};  ///< Most recent battery report.

    DWORD connect() noexcept override {
      ++connections;
      opened = opening == ERROR_SUCCESS;
      return opening;
    }

    bool connected() noexcept override {
      return opened;
    }

    void close() noexcept override {
      opened = false;
    }

    lvg::profile_mask_t available_profiles() noexcept override {
      return mask;
    }

    DWORD create_controller(std::uint32_t index, lvg::profile model) noexcept override {
      ++creates.at(index);
      selected = model;
      return std::exchange(creating, ERROR_SUCCESS);
    }

    DWORD destroy_controller(std::uint32_t) noexcept override {
      ++releases;
      return std::exchange(releasing, ERROR_SUCCESS);
    }

    DWORD submit_input_state(const lvg::input_state_request &request) noexcept override {
      inputs.at(request.controller_id) = request;
      return std::exchange(reporting, ERROR_SUCCESS);
    }

    DWORD submit_touch_state(const lvg::touch_state_request &request) noexcept override {
      ++touches;
      touch = request;
      return std::exchange(reporting, ERROR_SUCCESS);
    }

    DWORD submit_motion_state(const lvg::motion_state_request &request) noexcept override {
      motion = request;
      return std::exchange(reporting, ERROR_SUCCESS);
    }

    DWORD submit_battery_state(const lvg::battery_state_request &request) noexcept override {
      battery = request;
      return std::exchange(reporting, ERROR_SUCCESS);
    }

    DWORD poll_feedback(std::uint32_t, lvg::feedback_event *event) noexcept override {
      if (!std::exchange(polled, true)) {
        first_poll.set_value();
      }
      *event = feedback;
      return std::exchange(polling, ERROR_NO_MORE_ITEMS);
    }
  };

  /** @brief Keep global input configuration isolated between adapter tests. */
  class OpenVhfAdapterTest: public testing::Test {
  protected:
    config::input_t original = config::input;  ///< Restore on teardown.
    fake_device_t *device = nullptr;  ///< Owned by the adapter.
    std::unique_ptr<platf::open_vhf_input_t> pad;  ///< Production input path.
    platf::feedback_queue_t queue;  ///< Client mailbox.
    std::chrono::steady_clock::time_point now {};  ///< Controlled monotonic clock.
    const platf::gamepad_id_t id {0, 3};  ///< Distinct global and client indices.

    void SetUp() override {
      config::input.gamepad = "ds4";
      auto fake = std::make_unique<fake_device_t>();
      device = fake.get();
      pad = std::make_unique<platf::open_vhf_input_t>(std::move(fake));
      queue = mail::man->queue<platf::gamepad_feedback_msg_t>("open-vhf-test");
    }

    void TearDown() override {
      pad.reset();
      config::input = std::move(original);
    }

    /** @brief Advance the simulated time and service all active slots. */
    void tick(std::chrono::milliseconds elapsed = 8ms) {
      now += elapsed;
      pad->service_for_testing(now);
    }
  };

  TEST_F(OpenVhfAdapterTest, BackgroundWorkerPollsAndStopsWhileIdle) {
    auto fake = std::make_unique<fake_device_t>();
    auto first_poll = fake->first_poll.get_future();
    pad = std::make_unique<platf::open_vhf_input_t>(std::move(fake), false);
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    ASSERT_EQ(first_poll.wait_for(5s), std::future_status::ready);
    pad->destroy(0);
    EXPECT_FALSE(pad->owns(0));
    pad.reset();
  }

  TEST_F(OpenVhfAdapterTest, StoppedDeviceReopensAfterBoundedRetries) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    device->polling = ERROR_NOT_READY;
    tick();
    for (auto delay : {8ms, 25ms, 50ms}) {
      device->releasing = ERROR_NOT_READY;
      tick(delay);
    }
    EXPECT_FALSE(device->opened);
    tick(100ms);
    EXPECT_TRUE(device->opened);
    EXPECT_EQ(device->connections, 2u);
    EXPECT_EQ(device->creates[0], 2u);
  }

  TEST_F(OpenVhfAdapterTest, NegotiatedModelAndManualOverride) {
    config::input.gamepad = "auto";
    const auto series = platf::decode_gamepad_arrival((3u << 4) | LI_CTYPE_XBOX, 0, 0);
    const auto ds4 = platf::decode_gamepad_arrival((4u << 4) | LI_CTYPE_PS, 0, 0);
    ASSERT_TRUE(pad->allocate(id, series, queue));
    EXPECT_EQ(device->selected, lvg::profile::xbox_series);
    pad->destroy(0);
    ASSERT_TRUE(pad->allocate(id, ds4, queue));
    EXPECT_EQ(device->selected, lvg::profile::dualshock_4);
    pad->destroy(0);
    device->mask = lvg::profile_bit(lvg::profile::dualsense);
    ASSERT_TRUE(pad->allocate(id, ds4, queue));
    EXPECT_EQ(device->selected, lvg::profile::dualsense);
    pad->destroy(0);
    config::input.gamepad = "xseries";
    EXPECT_FALSE(pad->allocate(id, ds4, queue));
    EXPECT_FALSE(pad->available("x360"));
  }

  TEST_F(OpenVhfAdapterTest, RejectsInvalidSlotsAndFailedCreates) {
    EXPECT_FALSE(pad->allocate({-1, 0}, {}, queue));
    EXPECT_FALSE(pad->allocate({platf::MAX_GAMEPADS, 0}, {}, queue));
    EXPECT_FALSE(pad->owns(-1));
    EXPECT_NE(pad->rebind(id, queue), 0);
    device->creating = ERROR_BUSY;
    EXPECT_FALSE(pad->allocate(id, {}, queue));
    EXPECT_FALSE(pad->owns(0));
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    EXPECT_FALSE(pad->allocate(id, {}, queue));
    pad->destroy(0);
    pad->update(0, {});
    EXPECT_FALSE(pad->owns(0));
  }

  TEST_F(OpenVhfAdapterTest, RecoveryReplaysLatestStateAfterBusy) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    device->reporting = ERROR_DEVICE_REMOVED;
    pad->update(0, {platf::A, 0, 0, 0, 0, 0, 0});
    device->creating = ERROR_BUSY;
    tick();
    pad->update(0, {platf::B, 20, 25, -42, 300, 0, 0});
    tick(24ms);
    EXPECT_EQ(device->creates[0], 2u);
    device->creating = ERROR_BUSY;
    tick(1ms);
    tick(49ms);
    EXPECT_EQ(device->creates[0], 3u);
    tick(1ms);
    EXPECT_EQ(device->creates[0], 4u);
    EXPECT_EQ(device->releases, 1u);
    EXPECT_EQ(device->inputs[0].buttons, platf::B);
    EXPECT_EQ(device->inputs[0].left_y, 300);
    EXPECT_EQ(device->inputs[0].right_trigger, 25);
    EXPECT_TRUE(lvg::valid_request(&device->inputs[0], sizeof(lvg::input_state_request)));
  }

  TEST_F(OpenVhfAdapterTest, StatusAndFailedReplayRespectBackoff) {
    ASSERT_TRUE(pad->available("auto"));
    EXPECT_FALSE(device->opened);
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    device->reporting = ERROR_DEVICE_REMOVED;
    pad->update(0, {platf::A, 0, 0, 0, 0, 0, 0});
    EXPECT_FALSE(pad->available("auto"));
    device->reporting = ERROR_INVALID_DATA;
    tick();
    EXPECT_FALSE(pad->available("ds4"));
    pad->update(0, {});
    tick(24ms);
    EXPECT_EQ(device->creates[0], 2u);
    tick(1ms);
    EXPECT_TRUE(pad->available("ds4"));
    EXPECT_EQ(device->inputs[0].buttons, 0u);
    EXPECT_EQ(device->creates[0], 3u);
  }

  TEST_F(OpenVhfAdapterTest, MotionOnlyWakeAndRebind) {
    platf::gamepad_arrival_t arrival {};
    arrival.capabilities = LI_CCAP_GYRO;
    ASSERT_TRUE(pad->allocate(id, arrival, queue));
    ASSERT_TRUE(queue->pop(1ms));
    auto resumed = mail::man->queue<platf::gamepad_feedback_msg_t>("open-vhf-resumed");
    ASSERT_EQ(pad->rebind({0, 5}, resumed), 0);
    ASSERT_TRUE(resumed->pop(1ms));
    device->reporting = ERROR_DEVICE_REMOVED;
    pad->motion({id, LI_MOTION_TYPE_GYRO, 1.25f, std::numeric_limits<float>::infinity(), 1e28f});
    EXPECT_EQ(device->motion.x_milli, 1250);
    EXPECT_EQ(device->motion.y_milli, 0);
    EXPECT_EQ(device->motion.z_milli, (std::numeric_limits<std::int32_t>::max)());
    tick();
    EXPECT_EQ(device->creates[0], 2u);
    auto request = resumed->pop(1ms);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->id, 5);
    EXPECT_EQ(request->data.motion_event_state.motion_type, LI_MOTION_TYPE_GYRO);
    EXPECT_FALSE(queue->peek());
  }

  TEST_F(OpenVhfAdapterTest, TouchAndBatterySurviveResetWithoutStuckContacts) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    pad->touch({id, LI_TOUCH_EVENT_DOWN, 28, -1, 2, 0.1f});
    EXPECT_EQ(device->touch.x, 0);
    EXPECT_EQ(device->touch.y, 65535);
    pad->touch({id, LI_TOUCH_EVENT_DOWN, 45, 0, 0, 0});
    pad->touch({id, LI_TOUCH_EVENT_DOWN, 67, 0, 0, 0});
    EXPECT_EQ(device->touches, 2u);
    device->reporting = ERROR_DEVICE_REMOVED;
    pad->touch({id, LI_TOUCH_EVENT_MOVE, 28, 1, 0, 0.5f});
    pad->touch({id, LI_TOUCH_EVENT_UP, 45, 0, 0, 0});
    pad->battery({id, LI_BATTERY_STATE_CHARGING, 81});
    tick();
    EXPECT_EQ(device->touches, 4u);
    EXPECT_EQ(device->touch.contact_index, 0);
    EXPECT_EQ(device->touch.x, 65535);
    EXPECT_EQ(device->touch.event_type, static_cast<std::uint8_t>(lvg::touch_event::down));
    EXPECT_EQ(device->battery.percent, 81);
    device->reporting = ERROR_NOT_FOUND;
    pad->battery({id, LI_BATTERY_STATE_FULL, 100});
    pad->touch({id, LI_TOUCH_EVENT_CANCEL_ALL, 0, 0, 0, 0});
    tick();
    EXPECT_EQ(device->touches, 4u);
    EXPECT_EQ(device->creates[0], 3u);
  }

  TEST_F(OpenVhfAdapterTest, InvalidHandleRestoresBothControllers) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    ASSERT_TRUE(pad->allocate({1, 0}, {}, queue));
    pad->update(1, {platf::A, 0, 0, 0, 0, 0, 0});
    device->polling = ERROR_INVALID_HANDLE;
    device->opening = ERROR_NOT_READY;
    tick();
    EXPECT_FALSE(device->opened);
    EXPECT_TRUE(pad->owns(0));
    device->opening = ERROR_SUCCESS;
    device->inputs[1] = {};
    tick(30ms);
    ASSERT_TRUE(device->opened);
    EXPECT_EQ(device->creates[0], 2u);
    EXPECT_EQ(device->creates[1], 2u);
    EXPECT_EQ(device->inputs[1].buttons, platf::A);
    device->polling = ERROR_DEVICE_REMOVED;
    tick();
    tick();
    EXPECT_EQ(device->creates[0], 3u);
    EXPECT_EQ(device->creates[1], 2u);
  }

  TEST_F(OpenVhfAdapterTest, FailedReleaseDoesNotInvalidateSibling) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    ASSERT_TRUE(pad->allocate({1, 0}, {}, queue));
    device->releasing = ERROR_BUSY;
    pad->destroy(0);
    EXPECT_FALSE(pad->owns(0));
    EXPECT_FALSE(pad->allocate(id, {}, queue));
    EXPECT_TRUE(device->opened);
    tick();
    EXPECT_EQ(device->releases, 2u);
    EXPECT_TRUE(pad->allocate(id, {}, queue));
    EXPECT_TRUE(pad->owns(1));
    pad->destroy(1);
    device->releasing = ERROR_BUSY;
    pad->destroy(0);
    EXPECT_FALSE(device->opened);
  }

  TEST_F(OpenVhfAdapterTest, FeedbackHonorsPayloadTypeAndSize) {
    ASSERT_TRUE(pad->allocate(id, {}, queue));
    auto &event = device->feedback;
    lvg::generic_rumble_rgb_feedback rgb {123, 456, 78, 90, 12, 0};
    std::memcpy(event.payload, &rgb, sizeof(rgb));
    event.type = lvg::feedback_type::generic_rumble_rgb;
    event.payload_size = 1;
    device->polling = ERROR_SUCCESS;
    tick();
    EXPECT_FALSE(queue->peek());
    event.payload_size = sizeof(rgb);
    device->polling = ERROR_SUCCESS;
    tick();
    auto rumble = queue->pop(1ms);
    auto led = queue->pop(1ms);
    ASSERT_TRUE(rumble);
    ASSERT_TRUE(led);
    EXPECT_EQ(rumble->id, 3);
    EXPECT_EQ(rumble->data.rumble.lowfreq, 123);
    EXPECT_EQ(led->type, platf::gamepad_feedback_e::set_rgb_led);
    EXPECT_EQ(led->data.rgb_led.r, 78);
    event.type = lvg::feedback_type::generic_rumble;
    device->polling = ERROR_SUCCESS;
    tick();
    ASSERT_TRUE(queue->pop(1ms));
    EXPECT_FALSE(queue->peek());
  }
}  // namespace
#endif
