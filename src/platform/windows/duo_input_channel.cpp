/**
 * @file src/platform/windows/duo_input_channel.cpp
 * @brief Definitions for the Duo terminal input channel.
 *
 * The conversions are stated as free functions so that what a client event becomes can be read, and
 * tested, without a device, a session, or a pipe; the class only moves the bytes and keeps the state a
 * device would keep.
 */

// lib includes
#include <Windows.h>

// local includes
#include "duo_input_channel.h"
#include "duo_input_records.h"
#include "keylayout.h"
#include "src/logging.h"

// standard includes
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace platf {
  using namespace std::literals;

  namespace {
    /**
     * @brief The answer a pipe that is not being served gives.
     *
     * The names are not in every SDK's headers - MinGW's winerror.h does not carry ERROR_PIPE_NOT_AVAILABLE -
     * so the numbers are stated here with what they mean, because which of them arrives is the difference
     * between "this session has no input devices" and "something else went wrong".
     */
    constexpr DWORD duo_pipe_absent = 2;  ///< ERROR_FILE_NOT_FOUND: nobody has created that pipe name.
    constexpr DWORD duo_pipe_unavailable = 231;  ///< ERROR_PIPE_NOT_AVAILABLE: the name exists but no instance is listening.
    constexpr DWORD duo_pipe_closing = 230;  ///< ERROR_NO_DATA: the other end is gone.

    /**
     * @brief How long to leave a pipe that was not there alone before trying again.
     *
     * The channel is asked about on every event, and an event cannot wait: a client that types while the
     * devices are still being laid out, or after a session ended, must keep getting input through the
     * fallback. The wait is how often the channel is asked, not how long anything is delayed.
     */
    constexpr std::uint64_t duo_input_retry_ms = 5000;

    /**
     * @brief The virtual keys whose identity depends on the extended prefix.
     *
     * This is the list the `SendInput()` path already applies, restated here so a key reaches the keyboard
     * driver the same way whichever route it took. It is not decoration: without it the right-hand pair of
     * shift, alt, and control, and the navigation cluster, read as their main-block twins, and `VK_DIVIDE`
     * on the numpad reads as a plain slash.
     */
    bool duo_key_needs_e0(std::uint16_t virtual_key) {
      switch(virtual_key) {
        case VK_LWIN:
        case VK_RWIN:
        case VK_RMENU:
        case VK_RCONTROL:
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_UP:
        case VK_DOWN:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_DIVIDE:
        case VK_APPS:
          return true;
        default:
          return false;
      }
    }

    /**
     * @brief A clock for the retry wait, that does not care what the wall clock says.
     *
     * @return Milliseconds since boot.
     */
    std::uint64_t duo_now_ms() {
      return GetTickCount64();
    }

    /**
     * @brief Copy a pipe name into the characters a log line can carry.
     *
     * A pipe name built here is assembled from ASCII and decimal digits, so this is not a conversion, it
     * is a refusal to print something it was not given.
     *
     * @param text The name.
     * @return The name as ordinary characters, with `?` standing for anything unexpected.
     */
    std::string duo_printable(const std::wstring &text) {
      std::string out;
      out.reserve(text.size());
      for(const wchar_t character: text) {
        out.push_back(character <= 0x7F ? static_cast<char>(character) : '?');
      }
      return out;
    }
  }  // namespace

  duo_input_channel_t::~duo_input_channel_t() {
    close();
  }

  duo_record_t duo_keyboard_record(std::uint16_t make_code, bool release, bool e0, bool e1, std::uint16_t unit_id) {
    duo_record_t record {};
    record.keyboard.unit_id = unit_id;
    record.keyboard.make_code = make_code;
    record.keyboard.flags = (release ? DUO_KEY_BREAK : DUO_KEY_MAKE) | (e0 ? DUO_KEY_E0 : 0) | (e1 ? DUO_KEY_E1 : 0);
    record.keyboard.reserved = 0;
    record.keyboard.extra_information = 0;
    return record;
  }

  bool duo_keyboard_record_from_virtual_key(std::uint16_t virtual_key, bool release, bool extended, duo_record_t &out, std::string &why) {
    // The client reports a virtual key code, the device reports a scan code, and win32k maps it back to a
    // virtual key code and issues the key messages. Only the middle of that is a record.
    if(virtual_key == VK_PACKET) {
      why = "VK_PACKET is a virtual key packet, not a scan code, and stays on the injection path";
      return false;
    }

    if(virtual_key == VK_PAUSE) {
      // Pause is E1 1D 45 on a keyboard, and its break carries E1 F0 1D E0 F0 45. A single record with a
      // bare 0x45 is NumLock, which is a different key that changes what the numeric pad does.
      why = "Pause is a prefixed scan code sequence rather than one record, and stays on the injection path";
      return false;
    }

    if(virtual_key >= VK_TO_SCANCODE_MAP.size()) {
      why = "the scan code table has no entry above 0xFF, so this virtual key code cannot become a record";
      return false;
    }

    const std::uint8_t scan_code = VK_TO_SCANCODE_MAP[virtual_key];
    if(!scan_code) {
      why = "the host's scan code table has no code for this virtual key code, so it stays on the injection path";
      return false;
    }

    out = duo_keyboard_record(scan_code, release, extended || duo_key_needs_e0(virtual_key), false);
    return true;
  }

  duo_record_t duo_pointer_motion_record(std::int32_t x, std::int32_t y, bool absolute, bool to_virtual_desktop, std::uint32_t raw_buttons) {
    duo_record_t record {};
    record.mouse.unit_id = 0;
    record.mouse.flags = absolute ? DUO_MOUSE_MOVE_ABSOLUTE : DUO_MOUSE_MOVE_RELATIVE;
    if(absolute && to_virtual_desktop) {
      record.mouse.flags |= DUO_MOUSE_VIRTUAL_DESKTOP;
    }

    // A record that moves the pointer changes no buttons, so it states the state instead of pretending
    // nothing is held: a game that asks what was held while the pointer moved is asking about this field.
    record.mouse.button_flags = 0;
    record.mouse.button_data = 0;
    record.mouse.raw_buttons = raw_buttons;
    record.mouse.last_x = x;
    record.mouse.last_y = y;
    record.mouse.extra_information = 0;
    return record;
  }

  duo_record_t duo_pointer_button_record(int button, bool release, std::uint32_t &raw_buttons) {
    std::uint16_t transition = 0;
    std::uint16_t extra = 0;

    switch(button) {
      case 1:  // BUTTON_LEFT
        transition = release ? DUO_MOUSE_LEFT_BUTTON_UP : DUO_MOUSE_LEFT_BUTTON_DOWN;
        break;
      case 2:  // BUTTON_MIDDLE
        transition = release ? DUO_MOUSE_MIDDLE_BUTTON_UP : DUO_MOUSE_MIDDLE_BUTTON_DOWN;
        break;
      case 3:  // BUTTON_RIGHT
        transition = release ? DUO_MOUSE_RIGHT_BUTTON_UP : DUO_MOUSE_RIGHT_BUTTON_DOWN;
        break;
      case 4:  // BUTTON_EXTRA1
        transition = release ? DUO_MOUSE_BUTTON_4_UP : DUO_MOUSE_BUTTON_4_DOWN;
        extra = 1;  // XBUTTON1, which the record reports in ExtraInformation rather than in the buttons
        break;
      default:  // BUTTON_EXTRA2
        transition = release ? DUO_MOUSE_BUTTON_5_UP : DUO_MOUSE_BUTTON_5_DOWN;
        extra = 2;  // XBUTTON2
        break;
    }

    // The state a record carries is the transition that produced it, which is how the class driver reports
    // it and how the session's own mouse events read: a left press arriving as 0x0001 is the same number a
    // raw input event of that press reports.
    raw_buttons = transition;

    duo_record_t record {};
    record.mouse.unit_id = 0;
    record.mouse.flags = DUO_MOUSE_MOVE_RELATIVE;
    record.mouse.button_flags = transition;
    record.mouse.button_data = 0;
    record.mouse.raw_buttons = transition;
    record.mouse.last_x = 0;
    record.mouse.last_y = 0;
    record.mouse.extra_information = extra;
    return record;
  }

  std::vector<int> duo_wheel_notches(int distance) {
    std::vector<int> notches;

    // The magnitude is taken in a wider type, because the most negative value a client's wheel field can
    // carry has no positive partner in the same type, and negating it is not a thing the language allows.
    long long remaining = distance < 0 ? -(long long) distance : (long long) distance;
    const int sign = distance < 0 ? -1 : 1;

    while(remaining > 0 && notches.size() < static_cast<std::size_t>(duo_wheel_max_notches)) {
      const int notch = static_cast<int>(std::min<long long>(remaining, duo_wheel_notch));
      remaining -= notch;
      notches.push_back(sign * notch);
    }

    return notches;
  }

  duo_record_t duo_pointer_wheel_record(int distance, bool horizontal, std::uint32_t raw_buttons) {
    duo_record_t record {};
    record.mouse.unit_id = 0;
    record.mouse.flags = DUO_MOUSE_MOVE_RELATIVE;
    record.mouse.button_flags = horizontal ? DUO_MOUSE_HWHEEL : DUO_MOUSE_WHEEL;

    // The wheel amount is a 16 bit field in a mouse record, so a notch fits and a distance does not have
    // to. Callers hand this function one notch at a time.
    record.mouse.button_data = static_cast<std::uint16_t>(static_cast<std::int16_t>(distance));
    record.mouse.raw_buttons = raw_buttons;
    record.mouse.last_x = 0;
    record.mouse.last_y = 0;
    record.mouse.extra_information = 0;
    return record;
  }

  bool duo_input_channel_t::build_pipe_name() {
    DWORD session_id = 0;
    if(!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
      BOOST_LOG(error) << "Could not ask which session this process is running in, so it has no Duo input channel"sv;
      return false;
    }

    // DuoRds names the channel after the session whose devices it made, and this process runs in the
    // session it is streaming to, which is why the session id is asked for rather than configured.
    _pipe_name = L"\\\\.\\pipe\\Duo.RdsInput." + std::to_wstring(session_id);

    // Absolute coordinates are placed over the primary monitor unless the record says the virtual desktop,
    // and Sunshine's injection path asks for the virtual desktop. Comparing the two here keeps the two
    // routes in step on a multi-monitor session instead of assuming a session has one monitor.
    const int virtual_left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int virtual_top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    _virtual_desktop = virtual_left != 0 || virtual_top != 0 || virtual_width != GetSystemMetrics(SM_CXSCREEN) || virtual_height != GetSystemMetrics(SM_CYSCREEN);

    return true;
  }

  void duo_input_channel_t::note_failure(const char *what, DWORD error) {
    if(_refused_logged) {
      return;
    }
    _refused_logged = true;

    const std::string reason = (error == duo_pipe_absent || error == duo_pipe_unavailable)
      ? ", which is what a session that has no terminal input devices, or one whose input devices were "
        "removed with it, looks like"
      : "";

    BOOST_LOG(info) << "The Duo input channel at "sv << duo_printable(_pipe_name) << " could not be opened by " << what
                    << " (error " << error << reason << "), so keyboard and mouse events go through SendInput() for now"sv;
  }

  bool duo_input_channel_t::connect() {
    if(_pipe != INVALID_HANDLE_VALUE) {
      return true;
    }

    const std::uint64_t now = duo_now_ms();
    if(now < _next_attempt_ms) {
      return false;
    }
    _next_attempt_ms = now + duo_input_retry_ms;

    if(_pipe_name.empty() && !build_pipe_name()) {
      return false;
    }

    // The pipe is created by DuoRds as duplex, and this process only ever writes to it. It is LocalSystem,
    // which is the account the pipe's access control list admits along with Administrators, because it is
    // the account Duo starts the stream host in.
    _pipe = CreateFileW(_pipe_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if(_pipe == INVALID_HANDLE_VALUE) {
      note_failure("CreateFileW()", GetLastError());
      return false;
    }

    // Reading is not something this channel does, and the pipe is already message mode at the other end;
    // asking anyway costs nothing and a refusal here is not a reason to stop writing.
    DWORD read_mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(_pipe, &read_mode, nullptr, nullptr);

    BOOST_LOG(info) << "The Duo input channel at "sv << duo_printable(_pipe_name) << " is open, so this session's keyboard and mouse events "
                       "become records on the session's own terminal input devices"sv;
    _refused_logged = false;
    return true;
  }

  bool duo_input_channel_t::ready() const {
    return _pipe != INVALID_HANDLE_VALUE;
  }

  bool duo_input_channel_t::write_frame(std::uint16_t kind, const duo_record_t *records, std::uint32_t count) {
    if(!count || count > DUO_INPUT_MAX_RECORDS) {
      BOOST_LOG(error) << "Refusing to write "sv << count << " record(s) to the Duo input channel, which carries at most "
                       << DUO_INPUT_MAX_RECORDS << " in one frame"sv;
      return false;
    }

    duo_input_frame_t header {};
    header.version = DUO_INPUT_FRAME_VERSION;
    header.kind = kind;
    header.record_count = static_cast<std::uint16_t>(count);
    header.reserved = 0;

    const std::uint32_t record_size = kind == DUO_INPUT_KIND_KEYBOARD ? sizeof(duo_keyboard_record_t) : sizeof(duo_mouse_record_t);

    // One message per frame is the point of the frame: the other end compares the byte count against the
    // record count before it writes anything, so a frame is injected whole or not at all.
    std::uint8_t buffer[sizeof(duo_input_frame_t) + (DUO_INPUT_MAX_RECORDS * sizeof(duo_record_t))];
    std::memcpy(buffer, &header, sizeof(header));
    for(std::uint32_t index = 0; index < count; ++index) {
      std::memcpy(buffer + sizeof(header) + (index * record_size), records[index].bytes, record_size);
    }

    const DWORD total = static_cast<DWORD>(sizeof(header) + (count * record_size));
    DWORD written = 0;
    if(!WriteFile(_pipe, buffer, total, &written, nullptr) || written != total) {
      const DWORD error = GetLastError();

      // A pipe that is being closed is the session ending, or DuoRds closing the channel with it. It is not
      // a reason to warn about a bug: the fallback below is what keeps the stream usable either way.
      const std::string reason = error == duo_pipe_closing || error == duo_pipe_unavailable
        ? ", because the session's input channel went away" 
        : ", so this event goes through SendInput() instead";

      BOOST_LOG(info) << "Writing a "sv << total << " byte input frame to " << duo_printable(_pipe_name) << " failed with error "
                      << error << reason;
      close();
      _refused_logged = false;
      _next_attempt_ms = duo_now_ms() + duo_input_retry_ms;
      return false;
    }

    return true;
  }

  void duo_input_channel_t::keyboard(std::uint16_t virtual_key, bool release, bool extended, bool &handled, std::string &why) {
    handled = false;

    duo_record_t record {};
    if(!duo_keyboard_record_from_virtual_key(virtual_key, release, extended, record, why)) {
      return;
    }

    if(!connect()) {
      why = "the session's input channel is not open";
      return;
    }

    if(!write_frame(DUO_INPUT_KIND_KEYBOARD, &record, 1)) {
      why = "the session's input channel refused the record";
      return;
    }

    ++_keyboard_records;
    handled = true;
  }

  bool duo_input_channel_t::pointer_motion(std::int32_t x, std::int32_t y, bool absolute) {
    if(!connect()) {
      return false;
    }

    const duo_record_t record = duo_pointer_motion_record(x, y, absolute, _virtual_desktop, _raw_buttons);
    if(!write_frame(DUO_INPUT_KIND_MOUSE, &record, 1)) {
      return false;
    }

    ++_mouse_records;
    return true;
  }

  bool duo_input_channel_t::pointer_button(int button, bool release) {
    if(!connect()) {
      return false;
    }

    const duo_record_t record = duo_pointer_button_record(button, release, _raw_buttons);
    if(!write_frame(DUO_INPUT_KIND_MOUSE, &record, 1)) {
      return false;
    }

    ++_mouse_records;
    return true;
  }

  bool duo_input_channel_t::pointer_wheel(int distance, bool horizontal) {
    const std::vector<int> notches = duo_wheel_notches(distance);
    if(notches.empty()) {
      return true;
    }

    if(!connect()) {
      return false;
    }

    // A client reports a distance and a mouse reports notches, so the distance arrives as records of one
    // notch each - and, when there are more notches than a frame carries, as several frames, each of them a
    // whole number of records at the other end.
    for(std::size_t offset = 0; offset < notches.size(); offset += DUO_INPUT_MAX_RECORDS) {
      duo_record_t records[DUO_INPUT_MAX_RECORDS];
      std::uint32_t count = 0;

      for(std::size_t index = offset; index < notches.size() && count < DUO_INPUT_MAX_RECORDS; ++index, ++count) {
        records[count] = duo_pointer_wheel_record(notches[index], horizontal, _raw_buttons);
      }

      if(!write_frame(DUO_INPUT_KIND_MOUSE, records, count)) {
        return false;
      }

      _mouse_records += count;
    }

    return true;
  }

  void duo_input_channel_t::close() {
    if(_pipe == INVALID_HANDLE_VALUE) {
      return;
    }

    if(_keyboard_records || _mouse_records) {
      BOOST_LOG(info) << "The Duo input channel at "sv << duo_printable(_pipe_name) << " carried " << _keyboard_records
                      << " keyboard record(s) and " << _mouse_records << " mouse record(s) for this session"sv;
    }

    CloseHandle(_pipe);
    _pipe = INVALID_HANDLE_VALUE;
  }
}  // namespace platf
