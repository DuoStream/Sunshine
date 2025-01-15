/**
 * @file src/platform/windows/duo_input_records.h
 * @brief The keyboard and mouse records the Duo terminal input devices accept.
 *
 * A Duo session's keyboard and mouse are `terminpt.sys` devices on a per-session synthetic bus, and the
 * events written to them are the records the keyboard and mouse class drivers queue:
 * `KEYBOARD_INPUT_DATA` (12 bytes) and `MOUSE_INPUT_DATA` (24 bytes). DuoRds writes them on the device's
 * behalf with the terminal input stack's own write functions, `0x88804` for keyboard records and
 * `0x88808` for mouse records, and the driver rejects a buffer whose length is not a whole number of the
 * records it carries before it touches the queue.
 *
 * The layouts below are stated here, field for field, instead of being taken from `<ntddkbd.h>` and
 * `<ntddmou.h>`, because the conversion has to be readable - and testable - as arithmetic, and because a
 * mismatch between what Sunshine writes and what the driver walks would be a silent corruption rather
 * than a compile error. The size and offset assertions are what stop that: they fail the build if either
 * side drifts. `DuoRds/DuoInputDevices.h` declares the same two layouts on the reading side, and the two
 * sets of assertions are the contract between them.
 */

#ifndef SRC_PLATFORM_WINDOWS_DUO_INPUT_RECORDS_H_
#define SRC_PLATFORM_WINDOWS_DUO_INPUT_RECORDS_H_

#include <cstddef>
#include <cstdint>

/**
 * @brief A keyboard record as the keyboard class driver queues it.
 *
 * `UnitId` selects the device unit, which for a Duo session's single synthetic keyboard is 0.
 * `MakeCode` is the scan code - not a virtual key code: win32k maps the scan code to a virtual key code
 * and produces the `WM_KEYDOWN`/`WM_KEYUP` messages itself. `Flags` carries the make or break and the
 * `E0`/`E1` prefixes. `ExtraInformation` is the device's own addition and is zero for an event Sunshine
 * produced.
 */
struct duo_keyboard_record_t {
  std::uint16_t unit_id;
  std::uint16_t make_code;
  std::uint16_t flags;
  std::uint16_t reserved;
  std::uint32_t extra_information;
};

static_assert(sizeof(duo_keyboard_record_t) == 12, "a keyboard record must be 12 bytes, or terminpt walks the buffer wrong");
static_assert(offsetof(duo_keyboard_record_t, make_code) == 2, "MakeCode must be the second word of a keyboard record");
static_assert(offsetof(duo_keyboard_record_t, flags) == 4, "Flags must be the third word of a keyboard record");

/// Keyboard record flags, as `<ntddkbd.h>` defines them.
constexpr std::uint16_t DUO_KEY_MAKE = 0x0000;  ///< The key was pressed.
constexpr std::uint16_t DUO_KEY_BREAK = 0x0001;  ///< The key was released.
constexpr std::uint16_t DUO_KEY_E0 = 0x0002;  ///< The scan code carries the E0 prefix.
constexpr std::uint16_t DUO_KEY_E1 = 0x0004;  ///< The scan code carries the E1 prefix.
constexpr std::uint16_t DUO_KEY_TERMSRV_SET_LED = 0x0008;  ///< The terminal asked for a keyboard LED state.
constexpr std::uint16_t DUO_KEY_TERMSRV_SHADOW = 0x0010;  ///< The event shadows another device's event.
constexpr std::uint16_t DUO_KEY_TERMSRV_VKPACKET = 0x0020;  ///< The event carries a VK_PACKET.

/**
 * @brief A mouse record as the mouse class driver queues it.
 *
 * `Flags` says whether the coordinates in `LastX`/`LastY` are relative or absolute. `ButtonFlags`
 * carries a transition (a button going down or up, a wheel notch) and `ButtonData` carries the wheel
 * amount for those records. `RawButtons` carries the button state for records that change no button,
 * such as a pointer move, so a reader can tell what was held while the pointer moved.
 */
struct duo_mouse_record_t {
  std::uint16_t unit_id;
  std::uint16_t flags;
  union {
    std::uint32_t buttons;
    struct {
      std::uint16_t button_flags;
      std::uint16_t button_data;
    };
  };
  std::uint32_t raw_buttons;
  std::int32_t last_x;
  std::int32_t last_y;
  std::uint32_t extra_information;
};

static_assert(sizeof(duo_mouse_record_t) == 24, "a mouse record must be 24 bytes, or terminpt walks the buffer wrong");
static_assert(offsetof(duo_mouse_record_t, buttons) == 4, "the button union must be the third word of a mouse record");
static_assert(offsetof(duo_mouse_record_t, raw_buttons) == 8, "RawButtons must follow the button union");
static_assert(offsetof(duo_mouse_record_t, last_x) == 12, "LastX must follow RawButtons");

/// Mouse record indicator flags, as `<ntddmou.h>` defines them.
constexpr std::uint16_t DUO_MOUSE_MOVE_RELATIVE = 0x0000;  ///< LastX/LastY are a movement.
constexpr std::uint16_t DUO_MOUSE_MOVE_ABSOLUTE = 0x0001;  ///< LastX/LastY place the pointer.
constexpr std::uint16_t DUO_MOUSE_VIRTUAL_DESKTOP = 0x0002;  ///< Absolute coordinates span the virtual desktop.
constexpr std::uint16_t DUO_MOUSE_ATTRIBUTES_CHANGED = 0x0004;  ///< Requery the mouse attributes.
constexpr std::uint16_t DUO_MOUSE_MOVE_NOCOALESCE = 0x0008;  ///< Do not coalesce the resulting pointer moves.

/// Mouse button transitions, as `<ntddmou.h>` defines them.
constexpr std::uint16_t DUO_MOUSE_LEFT_BUTTON_DOWN = 0x0001;
constexpr std::uint16_t DUO_MOUSE_LEFT_BUTTON_UP = 0x0002;
constexpr std::uint16_t DUO_MOUSE_RIGHT_BUTTON_DOWN = 0x0004;
constexpr std::uint16_t DUO_MOUSE_RIGHT_BUTTON_UP = 0x0008;
constexpr std::uint16_t DUO_MOUSE_MIDDLE_BUTTON_DOWN = 0x0010;
constexpr std::uint16_t DUO_MOUSE_MIDDLE_BUTTON_UP = 0x0020;
constexpr std::uint16_t DUO_MOUSE_BUTTON_4_DOWN = 0x0040;
constexpr std::uint16_t DUO_MOUSE_BUTTON_4_UP = 0x0080;
constexpr std::uint16_t DUO_MOUSE_BUTTON_5_DOWN = 0x0100;
constexpr std::uint16_t DUO_MOUSE_BUTTON_5_UP = 0x0200;
constexpr std::uint16_t DUO_MOUSE_WHEEL = 0x0400;
constexpr std::uint16_t DUO_MOUSE_HWHEEL = 0x0800;

/// The state word a record that changes no button carries, spelled with the transition bits that set it.
constexpr std::uint32_t DUO_MOUSE_BUTTONS_ALL_OFF = 0x00000000;

/**
 * @brief One record slot, so a frame can be built from either kind without a second buffer.
 *
 * A slot is the size of the larger record. DuoRds only reads the first 12 bytes of a keyboard record and
 * the whole 24 of a mouse record, and it computes how many records a frame carries from the frame's byte
 * count, so the slot size is what the frame's arithmetic uses.
 */
union duo_record_t {
  duo_keyboard_record_t keyboard;
  duo_mouse_record_t mouse;
  std::uint8_t bytes[24];
};

static_assert(sizeof(duo_record_t) == 24, "a record slot must hold a whole mouse record");

/**
 * @brief The frame header DuoRds reads before the records.
 *
 * The header states the layout version, the kind of records that follow, and how many. DuoRds compares
 * `record_count * 12` or `record_count * 24` against the bytes it actually read and refuses the frame
 * when they disagree, so a frame cannot inject part of itself.
 *
 * The count is 16 bits wide because that is the width DuoRds reads it from, and a frame cannot carry more
 * records than 64 anyway, so nothing is lost by stating the same width here rather than a wider one. A live
 * measurement caught a 32 bit count and a 12 byte header on this side against DuoRds' 8 byte header: every
 * frame was refused, and the refusals are quoted in `docs/rds-input-devices-rea.md`.
 */
struct duo_input_frame_t {
  std::uint16_t version;
  std::uint16_t kind;
  std::uint16_t record_count;
  std::uint16_t reserved;
};

static_assert(sizeof(duo_input_frame_t) == 8, "the input frame header must be 8 bytes, which is what DuoRds copies out of a frame");
static_assert(offsetof(duo_input_frame_t, kind) == 2, "Kind must be the second word of a frame header");
static_assert(offsetof(duo_input_frame_t, record_count) == 4, "RecordCount must follow Kind in the same width DuoRds reads it in");

/// Frame record kinds, as `DuoRdsInputKind` numbers them in `DuoRds/DuoInputDevices.h`.
constexpr std::uint16_t DUO_INPUT_KIND_KEYBOARD = 0;  ///< Twelve byte keyboard records follow.
constexpr std::uint16_t DUO_INPUT_KIND_MOUSE = 1;  ///< Twenty four byte mouse records follow.
constexpr std::uint16_t DUO_INPUT_KIND_NONE = 0xFFFF;  ///< No kind at all, which DuoRds refuses; 0 is keyboard.

#endif  // SRC_PLATFORM_WINDOWS_DUO_INPUT_RECORDS_H_
