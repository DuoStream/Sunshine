/**
 * @file tests/unit/platform/windows/test_duo_input_channel.cpp
 * @brief Tests for what a client's keyboard and mouse events become on a Duo session's own input devices.
 *
 * A Duo session has a keyboard and a mouse of its own, made by DuoRds on the terminal input bus, and a
 * client's event reaches them as a class device record rather than as an injected event. What decides
 * whether an application sees an input device behind its raw input devices is the bytes of those records, so
 * these tests read the bytes: a scan code rather than a virtual key code, a make or a break, the extended
 * prefix where a key needs it, a pointer placed rather than pushed, a wheel as the notches a mouse reports.
 *
 * The values marked as measured below are what a live Duo session reported back for the same events, read out
 * of that session's own raw input stream: 'B' arrived as make code `0x30` and 'S' as `0x1F`, which is what the
 * host's scan code table says they should be, a key down arrived as the message `WM_KEYDOWN` with virtual key
 * `0x42` - which only something that mapped a scan code could do - and a left press reported `0x0001`. A record
 * that no longer matches them is a record that stopped meaning the same thing to the session.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <cstdint>
  #include <limits>
  #include <string>
  #include <vector>

  // local includes
  #include <src/platform/windows/duo_input_channel.h>
  #include <src/platform/windows/duo_input_records.h>

namespace {
  /**
   * @brief The virtual key codes a client's keyboard packet carries.
   *
   * They are written as numbers here, rather than as the names `<Windows.h>` gives them, so a test states what
   * a client puts on the wire and not what a header happens to call it this revision.
   */
  constexpr std::uint16_t vk_pause = 0x13;  ///< VK_PAUSE
  constexpr std::uint16_t vk_shift = 0x10;  ///< VK_SHIFT
  constexpr std::uint16_t vk_a = 0x41;  ///< VK_A
  constexpr std::uint16_t vk_b = 0x42;  ///< VK_B
  constexpr std::uint16_t vk_s = 0x53;  ///< VK_S
  constexpr std::uint16_t vk_lwin = 0x5B;  ///< VK_LWIN
  constexpr std::uint16_t vk_apps = 0x5D;  ///< VK_APPS, the menu key between right control and right alt
  constexpr std::uint16_t vk_packet = 0xE7;  ///< VK_PACKET, which carries a UTF-16 code unit instead of a key
  constexpr std::uint16_t vk_beyond = 0x0100;  ///< A virtual key code above the table a scan code comes from

  /**
   * @brief The scan codes the session's keyboard is expected to report.
   *
   * These are measured: a raw input event of a 'B' press in a Duo session carried make code `0x30` and a
   * virtual key of `0x42`, and 'S' carried `0x1F` and `0x53`. The virtual key is what win32k made of the scan
   * code, which is the proof that the record carried a scan code rather than the key the client named.
   */
  constexpr std::uint16_t scan_a = 0x1E;  ///< 30
  constexpr std::uint16_t scan_b = 0x30;  ///< 48
  constexpr std::uint16_t scan_s = 0x1F;  ///< 31

  /// The unit number of the session's own synthetic keyboard and mouse, which have no siblings.
  constexpr std::uint16_t unit_zero = 0;

  /// A wheel notch, which is the unit `<Windows.h>` names WHEEL_DELTA and a client's distance is counted in.
  constexpr int wheel_delta = 120;
}

TEST(DuoInputChannelTest, RecordSizesAreTheStridesTheTerminalInputDriverWalks) {
  // terminpt.sys walks a keyboard buffer in 12 byte steps and a mouse buffer in 24 byte steps, and refuses a
  // length that is not a whole number of them. A layout that drifts from those numbers would corrupt the
  // buffer rather than fail, which is why the same numbers are asserted on the reading side, in DuoRds.
  EXPECT_EQ(sizeof(duo_keyboard_record_t), 12u);
  EXPECT_EQ(sizeof(duo_mouse_record_t), 24u);
  EXPECT_EQ(sizeof(duo_record_t), 24u);
  EXPECT_EQ(sizeof(duo_input_frame_t), 8u);

  EXPECT_EQ(offsetof(duo_input_frame_t, kind), 2u);
  EXPECT_EQ(offsetof(duo_input_frame_t, record_count), 4u);

  EXPECT_EQ(offsetof(duo_keyboard_record_t, make_code), 2u);
  EXPECT_EQ(offsetof(duo_keyboard_record_t, flags), 4u);
  EXPECT_EQ(offsetof(duo_mouse_record_t, buttons), 4u);
  EXPECT_EQ(offsetof(duo_mouse_record_t, raw_buttons), 8u);
  EXPECT_EQ(offsetof(duo_mouse_record_t, last_x), 12u);
  EXPECT_EQ(offsetof(duo_mouse_record_t, last_y), 16u);
}

TEST(DuoInputChannelTest, AKeyBecomesAScanCodeAndAMakeOrABreak) {
  const duo_record_t pressed = platf::duo_keyboard_record(scan_b, false, false, false, unit_zero);
  EXPECT_EQ(pressed.keyboard.unit_id, unit_zero);
  EXPECT_EQ(pressed.keyboard.make_code, scan_b);
  EXPECT_EQ(pressed.keyboard.flags, DUO_KEY_MAKE);
  EXPECT_EQ(pressed.keyboard.extra_information, 0u);

  // A release is the same scan code with the break flag, because that is the whole of what a keyboard device
  // says about letting go of a key.
  const duo_record_t released = platf::duo_keyboard_record(scan_b, true, false, false, unit_zero);
  EXPECT_EQ(released.keyboard.make_code, scan_b);
  EXPECT_EQ(released.keyboard.flags, DUO_KEY_BREAK);
}

TEST(DuoInputChannelTest, AVirtualKeyFromTheClientBecomesTheScanCodeTheKeyboardReports) {
  duo_record_t record {};
  std::string why;

  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_b, false, false, record, why));
  EXPECT_EQ(record.keyboard.make_code, scan_b);
  EXPECT_EQ(record.keyboard.unit_id, unit_zero);

  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_s, true, false, record, why));
  EXPECT_EQ(record.keyboard.make_code, scan_s);
  EXPECT_EQ(record.keyboard.flags, DUO_KEY_BREAK);

  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_a, false, false, record, why));
  EXPECT_EQ(record.keyboard.make_code, scan_a);
  EXPECT_TRUE(why.empty());
}

TEST(DuoInputChannelTest, TheExtendedPrefixTravelsWithTheKeysThatNeedIt) {
  duo_record_t record {};
  std::string why;

  // The menu key is E0 5D on a keyboard. Without the prefix it is a different key, and a client that never
  // mentioned the prefix at all still means this one.
  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_apps, false, false, record, why));
  EXPECT_EQ(record.keyboard.make_code, 0x5D);
  EXPECT_EQ(record.keyboard.flags, DUO_KEY_E0);

  // Left Windows is also a prefixed key on both make and break.
  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_lwin, true, false, record, why));
  EXPECT_EQ(record.keyboard.make_code, 0x5B);
  EXPECT_EQ(record.keyboard.flags, DUO_KEY_BREAK | DUO_KEY_E0);

  // A key the client did report as extended keeps the prefix even when it is not on the list, and a key that
  // needs neither stays plain.
  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_a, false, true, record, why));
  EXPECT_EQ(record.keyboard.make_code, scan_a);
  EXPECT_EQ(record.keyboard.flags, DUO_KEY_E0);

  // Shift has no extended form of its own in this list, and the table gives it a main-block code.
  ASSERT_TRUE(platf::duo_keyboard_record_from_virtual_key(vk_shift, false, false, record, why));
  EXPECT_EQ(record.keyboard.flags, DUO_KEY_MAKE);
}

TEST(DuoInputChannelTest, KeysThatAreNotScanCodesSaySoInsteadOfBecomingSomethingElse) {
  duo_record_t record {};
  std::string why;

  // Pause is E1 1D 45 rather than one record. A bare 0x45 is NumLock, which is a key with consequences for
  // the numeric pad, so the honest answer is that this channel cannot state Pause.
  EXPECT_FALSE(platf::duo_keyboard_record_from_virtual_key(vk_pause, false, false, record, why));
  EXPECT_FALSE(why.empty());
  EXPECT_NE(why.find("Pause"), std::string::npos);

  // VK_PACKET carries a UTF-16 code unit, which is not a key a keyboard device was asked about.
  EXPECT_FALSE(platf::duo_keyboard_record_from_virtual_key(vk_packet, false, false, record, why));
  EXPECT_NE(why.find("VK_PACKET"), std::string::npos);

  // The table a scan code comes from is 256 entries wide, and a code above it is not a key this channel can
  // name. It is also not a licence to guess at one.
  EXPECT_FALSE(platf::duo_keyboard_record_from_virtual_key(vk_beyond, false, false, record, why));
  EXPECT_NE(why.find("above 0xFF"), std::string::npos);

  // A virtual key the host's table has no code for is reported as such, so the caller injects it instead of
  // the session receiving a neighbouring key.
  EXPECT_FALSE(platf::duo_keyboard_record_from_virtual_key(0x00, false, false, record, why));
  EXPECT_NE(why.find("no code"), std::string::npos);
}

TEST(DuoInputChannelTest, APointerMoveIsRelativeOrAbsoluteAndStatesWhatWasHeld) {
  // Relative motion is pixels, and a pointer that was placed somewhere reports the button state it moved in
  // rather than claiming nothing was held.
  const duo_record_t moved = platf::duo_pointer_motion_record(-40, 24, false, false, DUO_MOUSE_LEFT_BUTTON_DOWN);
  EXPECT_EQ(moved.mouse.unit_id, unit_zero);
  EXPECT_EQ(moved.mouse.flags, DUO_MOUSE_MOVE_RELATIVE);
  EXPECT_EQ(moved.mouse.last_x, -40);
  EXPECT_EQ(moved.mouse.last_y, 24);
  EXPECT_EQ(moved.mouse.button_flags, 0);
  EXPECT_EQ(moved.mouse.raw_buttons, (std::uint32_t) DUO_MOUSE_LEFT_BUTTON_DOWN);

  // Absolute motion is a place on the desktop, in the 0..65535 space the client's coordinates are already
  // scaled into, which is the shape that keeps a remote pointer out of the acceleration a relative record is
  // measured through.
  const duo_record_t placed = platf::duo_pointer_motion_record(0, 65535, true, false, DUO_MOUSE_BUTTONS_ALL_OFF);
  EXPECT_EQ(placed.mouse.flags, DUO_MOUSE_MOVE_ABSOLUTE);
  EXPECT_EQ(placed.mouse.last_x, 0);
  EXPECT_EQ(placed.mouse.last_y, 65535);

  // The virtual desktop is a decision about which desktop those coordinates belong to, and it is only a
  // decision when the coordinates are absolute.
  const duo_record_t spanning = platf::duo_pointer_motion_record(32768, 32768, true, true, DUO_MOUSE_BUTTONS_ALL_OFF);
  EXPECT_EQ(spanning.mouse.flags, DUO_MOUSE_MOVE_ABSOLUTE | DUO_MOUSE_VIRTUAL_DESKTOP);
  EXPECT_EQ(spanning.mouse.last_x, 32768);

  const duo_record_t relative_to_virtual = platf::duo_pointer_motion_record(1, 1, false, true, DUO_MOUSE_BUTTONS_ALL_OFF);
  EXPECT_EQ(relative_to_virtual.mouse.flags, DUO_MOUSE_MOVE_RELATIVE);
}

TEST(DuoInputChannelTest, APointerButtonIsTheTransitionAndTheStateThatFollowsIt) {
  std::uint32_t raw_buttons = DUO_MOUSE_BUTTONS_ALL_OFF;

  const duo_record_t pressed = platf::duo_pointer_button_record(1, false, raw_buttons);
  EXPECT_EQ(pressed.mouse.button_flags, DUO_MOUSE_LEFT_BUTTON_DOWN);
  EXPECT_EQ(pressed.mouse.raw_buttons, (std::uint32_t) DUO_MOUSE_LEFT_BUTTON_DOWN);
  EXPECT_EQ(pressed.mouse.button_data, 0);
  EXPECT_EQ(pressed.mouse.last_x, 0);
  EXPECT_EQ(pressed.mouse.last_y, 0);
  // A left press in a Duo session's raw input stream reported 0x0001, which is this value.
  EXPECT_EQ(raw_buttons, (std::uint32_t) DUO_MOUSE_LEFT_BUTTON_DOWN);

  const duo_record_t released = platf::duo_pointer_button_record(1, true, raw_buttons);
  EXPECT_EQ(released.mouse.button_flags, DUO_MOUSE_LEFT_BUTTON_UP);

  const duo_record_t right = platf::duo_pointer_button_record(3, false, raw_buttons);
  EXPECT_EQ(right.mouse.button_flags, DUO_MOUSE_RIGHT_BUTTON_DOWN);

  const duo_record_t middle = platf::duo_pointer_button_record(2, true, raw_buttons);
  EXPECT_EQ(middle.mouse.button_flags, DUO_MOUSE_MIDDLE_BUTTON_UP);

  // The two extra buttons are the one place a mouse record says which of a set it means, and it says it in
  // ExtraInformation rather than inventing a bit.
  const duo_record_t extra1 = platf::duo_pointer_button_record(4, false, raw_buttons);
  EXPECT_EQ(extra1.mouse.button_flags, DUO_MOUSE_BUTTON_4_DOWN);
  EXPECT_EQ(extra1.mouse.extra_information, 1u);

  const duo_record_t extra2 = platf::duo_pointer_button_record(5, true, raw_buttons);
  EXPECT_EQ(extra2.mouse.button_flags, DUO_MOUSE_BUTTON_5_UP);
  EXPECT_EQ(extra2.mouse.extra_information, 2u);
}

TEST(DuoInputChannelTest, AWheelDistanceBecomesTheNotchesAMouseReports) {
  EXPECT_TRUE(platf::duo_wheel_notches(0).empty());

  const std::vector<int> one = platf::duo_wheel_notches(wheel_delta);
  ASSERT_EQ(one.size(), 1u);
  EXPECT_EQ(one[0], wheel_delta);

  // A client that accumulated a fast scroll reports a distance. Splitting it keeps the total the client
  // asked for, and the remainder goes to the last notch rather than being rounded away.
  const std::vector<int> back = platf::duo_wheel_notches(-3 * wheel_delta);
  ASSERT_EQ(back.size(), 3u);
  EXPECT_EQ(back[0], -wheel_delta);
  EXPECT_EQ(back[2], -wheel_delta);

  const std::vector<int> uneven = platf::duo_wheel_notches(2 * wheel_delta + 60);
  ASSERT_EQ(uneven.size(), 3u);
  EXPECT_EQ(uneven[2], 60);

  int total = 0;
  for(const int notch: uneven) {
    total += notch;
  }
  EXPECT_EQ(total, 2 * wheel_delta + 60);

  // Amounts under a notch still fit the field a mouse carries a wheel in, which is 16 bits wide.
  const std::vector<int> small = platf::duo_wheel_notches(1);
  ASSERT_EQ(small.size(), 1u);
  EXPECT_EQ(small[0], 1);

  const duo_record_t wheel = platf::duo_pointer_wheel_record(-wheel_delta, false, DUO_MOUSE_LEFT_BUTTON_DOWN);
  EXPECT_EQ(wheel.mouse.button_flags, DUO_MOUSE_WHEEL);
  EXPECT_EQ((std::int16_t) wheel.mouse.button_data, -wheel_delta);
  EXPECT_EQ(wheel.mouse.raw_buttons, (std::uint32_t) DUO_MOUSE_LEFT_BUTTON_DOWN);

  const duo_record_t horizontal = platf::duo_pointer_wheel_record(wheel_delta, true, DUO_MOUSE_BUTTONS_ALL_OFF);
  EXPECT_EQ(horizontal.mouse.button_flags, DUO_MOUSE_HWHEEL);
  EXPECT_EQ((std::int16_t) horizontal.mouse.button_data, wheel_delta);
}

TEST(DuoInputChannelTest, AWheelSplitIsBoundedAgainstAClientThatStatesAnImpossibleDistance) {
  // A client's wheel field is a 32 bit signed number. Splitting the most negative value it can carry would
  // produce tens of millions of records, which is a way for one packet to spend the stream host's time
  // queueing motion nobody made.
  const std::vector<int> largest = platf::duo_wheel_notches(std::numeric_limits<int>::min());
  EXPECT_EQ(largest.size(), (std::size_t) platf::duo_wheel_max_notches);

  for(const int notch: largest) {
    EXPECT_LT(notch, 0);
    EXPECT_GE(notch, -wheel_delta);
  }

  const std::vector<int> most = platf::duo_wheel_notches(std::numeric_limits<int>::max());
  EXPECT_EQ(most.size(), (std::size_t) platf::duo_wheel_max_notches);
  for(const int notch: most) {
    EXPECT_GT(notch, 0);
    EXPECT_LE(notch, wheel_delta);
  }
}

#endif
