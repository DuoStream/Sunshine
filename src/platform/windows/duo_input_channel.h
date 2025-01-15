/**
 * @file src/platform/windows/duo_input_channel.h
 * @brief Declarations for the Duo terminal input channel.
 *
 * A Duo session has a keyboard and a mouse that are real Windows input devices: `terminpt.sys`
 * (`FILE_DEVICE_TERMSRV`, device type `0x38`) enumerated on a per-session synthetic bus, one pair of
 * devnodes per session, created by DuoRds inside TermService. win32k's raw input manager puts those
 * devices on the per-session list, so `GetRawInputDeviceInfoW(RIDI_DEVICEINFO)` reports a keyboard and
 * a mouse for the session and an application that refuses to run without an input device behind its
 * raw input devices sees one.
 *
 * That device identity is what the injection path cannot give. `SendInput()` posts events into the
 * session's input stream, and an application that enumerates devices, filters on a device handle, or
 * asks a game's input system what hardware it has, still finds nothing. This channel therefore sends
 * the client's keyboard and mouse events as **class device input records** - `KEYBOARD_INPUT_DATA` and
 * `MOUSE_INPUT_DATA` - to the terminal input stack, where they enter the device's own input queue and
 * reach the session as that device's input, exactly as `rdpcorets.dll` feeds Microsoft's Remote
 * Desktop devices.
 *
 * The records cannot be written from a process inside the session. terminpt.sys answers its control
 * functions only on its class device object, reached through the namespace
 * `\\.\TermInptCDO\<session>\<PDO name>`, and `IRP_MJ_CREATE` on that namespace is gated on a token
 * membership test against the service SID of TermService (`S-1-5-80-446051430-1559341753-4161941529-
 * 1950928533-810483104`): every other token is refused `ERROR_ACCESS_DENIED`, including a SYSTEM
 * process in the session. DuoRds, which is loaded into TermService's own `svchost`, is the only
 * process in the Duo stack that can open it, so it opens the devices once per session, reads a
 * win32k-readable handle out of the driver with control function `0x203`, hands that handle to the
 * RDP server through `IWRdsProtocolConnection::GetInputHandles`, and exposes a named pipe:
 *
 * ```
 * \\.\\pipe\\Duo.RdsInput.<session id>
 * ```
 *
 * The pipe is message mode, written by the process that owns the client's input - here Sunshine, which
 * Duo starts as LocalSystem inside the instance session - and read by DuoRds, which writes each frame's
 * records to the device with the same control functions rdpcorets uses:
 *
 * | Control function | Code       | Record               | Size |
 * | ---------------- | ---------- | -------------------- | ---- |
 * | `0x201` (write)  | `0x88804`  | `KEYBOARD_INPUT_DATA` | 12   |
 * | `0x202` (write)  | `0x88808`  | `MOUSE_INPUT_DATA`    | 24   |
 *
 * A frame is one header followed by whole records:
 *
 * ```
 * struct { uint16 version = 1; uint16 kind; uint16 record_count; uint16 reserved; <records> }
 * ```
 *
 * with `kind` 0 for the 12-byte keyboard records and 1 for the 24-byte mouse records - the numbers
 * `DuoRdsInputKind` gives them - at most 64 records in one frame. DuoRds checks the byte count against
 * `record_count` before it writes anything and refuses a mismatch, so a frame that lies about its own length
 * is logged and dropped rather than partially injected. Stating the header differently on this side is not a
 * harmless difference: it is what made every frame from an early build of this channel be refused.
 *
 * What the records do inside the session was measured, and it is what the conversions below assume:
 *
 * - win32k turns `MakeCode` into a virtual key code itself: scan code `0x1e` arrives as
 *   `VKey 0x41` with `Message 0x0100` (`WM_KEYDOWN`), and a break record arrives as `0x0101`. A
 *   transport that only moved bytes could not produce a virtual key code, so this channel sends scan
 *   codes and lets the keyboard driver's consumer do the mapping.
 * - `MOUSE_MOVE_ABSOLUTE` coordinates are normalised over the desktop, 0..65535, which is the space
 *   Sunshine's `abs_mouse()` already scales client coordinates into.
 * - Adjacent relative-motion records with no button change are joined before the session sees them:
 *   four records arrived as two events, with the sums preserved. `MOUSE_MOVE_NOCOALESCE` reached the
 *   reported events and did not stop the joining, so it is the device queue rather than the window
 *   manager, and sending one record per client event is the same shape `SendInput()` already produced.
 * - win32k applies the pointer's own acceleration to relative deltas: a net `(+53, -27)` moved the
 *   cursor `(+51, -63)`, and cancelling motion did not cancel. Absolute motion is the faithful shape
 *   for a remote pointer, and it is the shape a Duo client already reports.
 *
 * Functions that cannot be expressed as a class record - a virtual key with no scan code mapping, or
 * `VK_PAUSE`, whose real keyboard sequence is the `E1` prefix rather than a bare scan code - report
 * that they did not handle the event so the caller can fall back to `SendInput()`. Nothing here
 * replaces the touch and pen path, which uses the synthetic pointer device API, or the gamepad path,
 * which is a DuoHid device and already has its own device identity.
 */
#pragma once

// local includes
#include "duo_input_records.h"

// standard includes
#include <cstdint>
#include <string>
#include <vector>

// lib includes
#include <Windows.h>

#ifdef SUNSHINE_TESTS
  // local includes
  #include "src/platform/common.h"  // for platf::input_t, which the test accessor below takes
#endif

namespace platf {

/**
 * @brief The pipe DuoRds creates for one Duo session's terminal input devices.
 */
constexpr std::uint16_t DUO_INPUT_FRAME_VERSION = 1;  ///< Frame header layout version DuoRds accepts.
constexpr std::uint32_t DUO_INPUT_MAX_RECORDS = 64;   ///< Records allowed in one frame, matching DuoRds.

/**
 * @brief A mouse reports a wheel one notch at a time, and this is how wide a notch is.
 */
constexpr int duo_wheel_notch = 120;  ///< WHEEL_DELTA, the unit a client reports a wheel distance in too.

/**
 * @brief The most notches one wheel distance is split into.
 *
 * A client's wheel field is a 32 bit signed number, and a distance that large would become millions of
 * records, which is one way for a single packet to spend the stream host's time. The cap is far above what a
 * hand produces, and a distance that reaches it is a client stating something no mouse could, so the
 * remainder is left out rather than queued.
 */
constexpr int duo_wheel_max_notches = 512;

/**
 * @brief Convert a keyboard event into a `KEYBOARD_INPUT_DATA` record.
 *
 * @param make_code The scan code the keyboard device should report.
 * @param release `true` for a break, `false` for a make.
 * @param e0 Report the scan code with the `E0` prefix, which is how the extended keys are told apart
 * from their main-block twins.
 * @param e1 Report the scan code with the `E1` prefix.
 * @param unit_id The unit number of the device the record belongs to.
 * @return The record, ready to write.
 */
[[nodiscard]] duo_record_t duo_keyboard_record(std::uint16_t make_code, bool release, bool e0, bool e1, std::uint16_t unit_id = 0);

/**
 * @brief Convert a client's virtual key code into a keyboard record.
 *
 * The client sends virtual key codes, the device reports scan codes, and win32k maps them back. The
 * table used here is the one Sunshine already uses for `SendInput()`, so a key that reaches the session
 * today reaches it the same way, and a key the table cannot express is named instead of guessed at.
 *
 * @param virtual_key The Windows virtual key code the client reported.
 * @param release `true` for a key up, `false` for a key down.
 * @param extended The client reported this key as extended.
 * @param out Receives the record when the function returns `true`.
 * @param why Receives a short reason when the function returns `false`.
 * @return `true` when the event is expressible as a device record.
 */
[[nodiscard]] bool duo_keyboard_record_from_virtual_key(std::uint16_t virtual_key, bool release, bool extended, duo_record_t &out, std::string &why);

/**
 * @brief Convert a pointer move into a `MOUSE_INPUT_DATA` record.
 *
 * @param x The horizontal component, in pixels for a relative move or in the 0..65535 normalised
 * desktop space for an absolute one.
 * @param y The vertical component, in the same space.
 * @param absolute `true` to place the pointer, `false` to move it by an amount.
 * @param to_virtual_desktop Map absolute coordinates over the virtual desktop instead of the primary
 * monitor's work area, which is what `SendInput()` does with `MOUSEEVENTF_VIRTUALDESK`.
 * @param raw_buttons The button state the session was last told about, carried on a record that changes
 * no buttons.
 * @return The record, ready to write.
 */
[[nodiscard]] duo_record_t duo_pointer_motion_record(std::int32_t x, std::int32_t y, bool absolute, bool to_virtual_desktop, std::uint32_t raw_buttons);

/**
 * @brief Convert a pointer button transition into a `MOUSE_INPUT_DATA` record.
 *
 * @param button Sunshine's button number: 1 left, 2 middle, 3 right, 4 first extra, anything else the
 * second extra.
 * @param release `true` for the press ending, `false` for it beginning.
 * @param raw_buttons In and out: the state word the previous records left, updated by this transition.
 * @return The record, ready to write.
 */
[[nodiscard]] duo_record_t duo_pointer_button_record(int button, bool release, std::uint32_t &raw_buttons);

/**
 * @brief Convert a wheel notch into a `MOUSE_INPUT_DATA` record.
 *
 * @param distance The client's distance in `WHEEL_DELTA` units, already signed.
 * @param horizontal `true` for the horizontal wheel.
 * @param raw_buttons The button state the session was last told about.
 * @return The record, ready to write.
 */
[[nodiscard]] duo_record_t duo_pointer_wheel_record(int distance, bool horizontal, std::uint32_t raw_buttons);

/**
 * @brief Split a wheel distance into the notch amounts a mouse reports.
 *
 * A client reports a wheel as a distance in `WHEEL_DELTA` units, which is several notches when the client
 * accumulated them, and a mouse reports one notch at a time. Splitting keeps the total the client asked for
 * while giving the device's queue the shape it expects, and keeps every amount inside the 16 bit field a
 * mouse record carries a wheel in. A distance that is not a whole number of notches leaves the remainder to
 * the last record, so the split is exact rather than rounded.
 *
 * @param distance The signed distance, in `WHEEL_DELTA` units.
 * @return The signed notch amounts to write, in order, empty for no distance.
 */
[[nodiscard]] std::vector<int> duo_wheel_notches(int distance);

/**
 * @brief Write Sunshine's keyboard and mouse events to the Duo session's terminal input devices.
 *
 * The channel is a client of DuoRds' pipe. It connects lazily, reports why it cannot connect once per
 * attempt rather than per event, and gives up the write - returning `false` - whenever the pipe is not
 * there or a write fails, so the caller's `SendInput()` fallback keeps the session usable while the
 * devices are missing, being rebuilt, or being torn down with the session.
 */
class duo_input_channel_t {
public:
  duo_input_channel_t() = default;
  ~duo_input_channel_t();

  duo_input_channel_t(const duo_input_channel_t &) = delete;
  duo_input_channel_t &operator=(const duo_input_channel_t &) = delete;

  /**
   * @brief Try to open the session's input pipe, if it is not open already.
   *
   * @return `true` when the pipe is open.
   */
  bool connect();

  /**
   * @brief Whether the channel is ready to write right now.
   *
   * @return `true` when a write is worth attempting.
   */
  bool ready() const;

  /**
   * @brief Write a client's key to the session's keyboard.
   *
   * @param virtual_key The virtual key code the client reported.
   * @param release `true` for a key up, `false` for a key down.
   * @param extended The client reported the key as extended.
   * @param handled Set to `true` when the record was written; `false` means the caller must inject the
   * event itself, which is the answer for a key this channel cannot express as a device record too.
   * @param why Filled with the reason when the event was not written.
   */
  void keyboard(std::uint16_t virtual_key, bool release, bool extended, bool &handled, std::string &why);

  /**
   * @brief Write a pointer move to the session's mouse.
   *
   * @param x Pixels for a relative move, or a 0..65535 coordinate for an absolute one.
   * @param y The vertical component in the same space.
   * @param absolute `true` to place the pointer.
   * @return `true` when the record was written.
   */
  bool pointer_motion(std::int32_t x, std::int32_t y, bool absolute);

  /**
   * @brief Write a pointer button transition to the session's mouse.
   *
   * @param button Sunshine's button number.
   * @param release `true` for the press ending.
   * @return `true` when the record was written.
   */
  bool pointer_button(int button, bool release);

  /**
   * @brief Write a wheel distance to the session's mouse, one notch per record.
   *
   * A client reports a wheel as a distance in `WHEEL_DELTA` units, which can be several notches at once
   * when the client accumulates them. A mouse reports one notch at a time, so the distance is split into
   * records and written as one frame.
   *
   * @param distance The signed distance, in `WHEEL_DELTA` units.
   * @param horizontal `true` for the horizontal wheel.
   * @return `true` when every record of the frame was written.
   */
  bool pointer_wheel(int distance, bool horizontal);

  /**
   * @brief The button state carried on records that change no buttons.
   *
   * @return The state word built from the button transitions written so far.
   */
  std::uint32_t raw_buttons() const {
    return _raw_buttons;
  }

  /**
   * @brief Name the pipe this channel is aimed at, for logs and for an operator checking the session.
   *
   * @return The pipe path, or an empty string when the session id is not known.
   */
  const std::wstring &pipe_name() const {
    return _pipe_name;
  }

  /**
   * @brief How many records this channel wrote, for the close-time log statement.
   *
   * @param keyboard_or_mouse The counter to read.
   * @return The number of records written.
   */
  std::uint64_t records_written(bool keyboard) const {
    return keyboard ? _keyboard_records : _mouse_records;
  }

  /**
   * @brief Close the pipe, logging what the channel carried.
   */
  void close();

private:
  /**
   * @brief Write one frame header plus its records.
   *
   * @param kind The record kind.
   * @param record The records to write.
   * @param count How many records follow the header.
   * @return `true` when the whole frame was accepted by the pipe.
   */
  bool write_frame(std::uint16_t kind, const duo_record_t *record, std::uint32_t count);

  /**
   * @brief Compose the pipe name from the session this process is running in.
   *
   * @return `true` when the session id was found and the name was built.
   */
  bool build_pipe_name();

  void note_failure(const char *what, DWORD error);

  HANDLE _pipe {INVALID_HANDLE_VALUE};  ///< The session's input pipe, or `INVALID_HANDLE_VALUE`.
  std::wstring _pipe_name {};  ///< The pipe this channel is aimed at.
  bool _virtual_desktop {false};  ///< Whether the session's virtual desktop differs from its primary monitor.
  std::uint32_t _raw_buttons {0};  ///< Button state carried on records that change no buttons.
  std::uint64_t _next_attempt_ms {0};  ///< Do not retry a failed connect before this monotonic time.
  bool _refused_logged {false};  ///< Log the reason for a missing channel once per reason, not per event.
  std::uint64_t _keyboard_records {0};  ///< Keyboard records written to this session's devices.
  std::uint64_t _mouse_records {0};  ///< Mouse records written to this session's devices.
};

#ifdef SUNSHINE_TESTS
  /**
   * @brief The channel an `input_t` is using, for a test that has to know where an event went.
   *
   * Whether a keyboard event reached the session's keyboard or was injected at the session is the whole of what
   * this feature changes, and it is not visible from the event itself. The counters are the answer, and they
   * are only worth exposing to a test.
   *
   * @param input The platform input backend a test created.
   * @return The channel that backend writes to.
   */
  duo_input_channel_t *duo_input_channel_for_tests(input_t &input);
#endif
}  // namespace platf
