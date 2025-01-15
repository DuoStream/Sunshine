/**
 * @file tests/unit/platform/windows/test_duo_input_routing.cpp
 * @brief Tests that a Duo session's keyboard and mouse events take the device route instead of injection.
 *
 * The feature being tested is a choice of route: a client's key either becomes a record on the session's own
 * keyboard, or it becomes an injected event that no application can attribute to a device. Which one happened
 * is not visible in the event, so this test asks the channel how many records it wrote before and after the
 * events, and expects the difference to be the events.
 *
 * It only means something when it runs inside a Duo session, and it is skipped elsewhere. Duo's
 * `HKLM\\SOFTWARE\\Duo\\Instances\\<instance>\\AutoStartApplications` with `RunAsSystem=1` is how it is put
 * into a session, which is the same account and the same kind of session-local start the production stream
 * host runs under, so the token, the session id, and the pipe are the ones the product uses rather than ones
 * a test invented.
 *
 * The events it writes are the events a client writes. Another process in the same session, watching raw
 * input, sees them arrive as that session's keyboard and mouse - with the virtual key codes win32k produced
 * from the scan codes, which is the part no transport could fake. What it reports is a measurement, and this
 * file states what it expects that measurement to say.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <chrono>
  #include <cstdint>
  #include <string>
  #include <thread>

  // lib includes
  #include <Windows.h>

  // local includes
  #include <src/platform/common.h>
  #include <src/platform/windows/duo_input_channel.h>
  #include <src/platform/windows/duo_input_records.h>

namespace {
  /**
   * @brief The keys this test presses.
   *
   * They are chosen because their scan codes are known from the host's own table and were already seen in a
   * live session's raw input stream: 'B' as `0x30`, 'S' as `0x1F`, and the menu key as `0x5D` with the `E0`
   * prefix. A test that pressed keys whose codes it had to guess at would be checking its own guess.
   */
  constexpr std::uint16_t vk_b = 0x42;  ///< VK_B, scan code 0x30
  constexpr std::uint16_t vk_s = 0x53;  ///< VK_S, scan code 0x1F
  constexpr std::uint16_t vk_apps = 0x5D;  ///< VK_APPS, scan code 0x5D, extended

  /// How many keyboard records the events below are expected to become.
  constexpr std::uint64_t expected_keyboard_records = 3;

  /**
   * @brief The pointer events, and how many records they are expected to become.
   *
   * One relative move, a press and its release, a wheel distance of two notches - which a mouse reports as
   * two records - and one absolute placement.
   */
  constexpr std::uint64_t expected_mouse_records = 6;

  /**
   * @brief The client surface the pointer coordinates are stated in.
   *
   * The stream reports the surface a client is mapping onto, and the host maps it onto the desktop it is
   * capturing. Using the session's own desktop size here is what makes the pointer's landing point something
   * a watcher can compare against rather than something only the test knows.
   */
  constexpr platf::touch_port_t stream_surface {
    0,
    0,
    1920,
    1080,
    1920,
    1080
  };

  /// Where on that surface the pointer is placed, which is a quarter across and a quarter down.
  constexpr float place_x = 480.0f;
  constexpr float place_y = 270.0f;

  /**
   * @brief How long to wait before writing anything.
   *
   * The watcher in the session is started at the same time this test is, and it has to register its raw input
   * window before there is something to report. This is a coordination delay, not a device property.
   */
  constexpr std::chrono::seconds watcher_grace {12};
}

TEST(DuoInputRoutingTest, ClientEventsReachTheSessionsOwnInputDevices) {
  platf::input_t input = platf::input();
  ASSERT_NE(input.get(), nullptr);

  auto *channel = platf::duo_input_channel_for_tests(input);
  ASSERT_NE(channel, nullptr);

  if(!channel->connect()) {
    GTEST_SKIP() << "this session has no Duo input channel; run this test inside a Duo session, which is where "
                    "the route it checks exists";
  }

  // The channel is named after the session it belongs to, and this process learns that name from the session
  // it is running in. DuoRds does the same on the other side of the pipe, so agreeing here is the two ends of
  // the feature agreeing about which session's devices an event is for.
  DWORD session_id = 0;
  ASSERT_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &session_id));
  EXPECT_EQ(channel->pipe_name(), L"\\\\.\\pipe\\Duo.RdsInput." + std::to_wstring(session_id));

  std::this_thread::sleep_for(watcher_grace);

  const std::uint64_t keyboards_before = channel->records_written(true);
  const std::uint64_t mice_before = channel->records_written(false);

  // A key down and its key up, and one key that only exists with the extended prefix.
  platf::keyboard_update(input, vk_b, false, 0);
  platf::keyboard_update(input, vk_b, true, 0);
  platf::keyboard_update(input, vk_apps, false, 0);

  // Pointer motion, a press and its release, a wheel distance that a mouse reports as two notches, and a
  // pointer placed rather than pushed.
  platf::move_mouse(input, 30, -20);
  platf::button_mouse(input, 1, false);
  platf::button_mouse(input, 1, true);
  platf::scroll(input, 2 * 120);
  platf::abs_mouse(input, stream_surface, place_x, place_y);

  // The whole of the claim: these events left as records on the session's devices. A number that comes up
  // short means some event fell back to injection, which is the thing this feature exists to stop.
  EXPECT_EQ(channel->records_written(true), keyboards_before + expected_keyboard_records);
  EXPECT_EQ(channel->records_written(false), mice_before + expected_mouse_records);

  // The channel closes its pipe with the backend it belongs to, and the records it carried are the evidence a
  // support reading has that the route was in use for this session.
  channel->close();
}

#endif
