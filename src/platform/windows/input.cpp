/**
 * @file src/platform/windows/input.cpp
 * @brief Definitions for input handling on Windows.
 */
#define WINVER 0x0A00

// platform includes
#include <Windows.h>

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <thread>

// local includes
#include "duo_battery.h"
#include "duo_input_channel.h"
#include "keylayout.h"
#include "misc.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"

#ifdef __MINGW32__
WINUSERAPI HSYNTHETICPOINTERDEVICE WINAPI CreateSyntheticPointerDevice(POINTER_INPUT_TYPE pointerType, ULONG maxCount, POINTER_FEEDBACK_MODE mode);
WINUSERAPI BOOL WINAPI InjectSyntheticPointerInput(HSYNTHETICPOINTERDEVICE device, CONST POINTER_TYPE_INFO *pointerInfo, UINT32 count);
WINUSERAPI VOID WINAPI DestroySyntheticPointerDevice(HSYNTHETICPOINTERDEVICE device);

/**
 * @brief The supported controller types.
 */
typedef enum _DUO_CONTROLLER_TYPE {
  DuoControllerTypeXbox = 0,
  DuoControllerTypeDualShock4 = 1,
  DuoControllerTypeDualSense = 2,
  DuoControllerTypeDualSenseEdge = 3,
} DUO_CONTROLLER_TYPE;

/**
 * @brief Where a DuoHid output report came from.
 */
typedef enum _DUO_HID_OUTPUT_SOURCE {
  DUO_HID_OUTPUT_SOURCE_HID_OUTPUT = 0,  // 0 = HID output report
  DUO_HID_OUTPUT_SOURCE_HID_FEATURE = 1,  // 1 = HID feature report
  DUO_HID_OUTPUT_SOURCE_XINPUT = 2,  // 2 = XInput rumble, taken by the XUSB companion
  DUO_HID_OUTPUT_SOURCE_FEATURE_READ = 3,  // 3 = a feature report the consumer asked for
} DUO_HID_OUTPUT_SOURCE;

/**
 * @brief Which decoded motor fields an output report actually carried.
 *
 * A feature read, a configuration write and an LED change all arrive through the same callback, and
 * none of them carry a motor to report. That is not an error; it is why the report says what it holds
 * instead of leaving the call site to guess from a report id.
 */
typedef enum _DUO_HID_OUTPUT_MOTOR_FIELDS {
  DUO_HID_OUTPUT_MOTOR_LEFT = 0x1,
  DUO_HID_OUTPUT_MOTOR_RIGHT = 0x2,
} DUO_HID_OUTPUT_MOTOR_FIELDS;

/**
 * @brief One output report from a DuoHid controller, with this controller's profile already applied to
 *        the one thing in it that this file needs a value for: the rumble motors.
 *
 * Which byte of an output report carries which motor is a property of the profile, not of the consumer.
 * The DualSense and DualSense Edge put them at report bytes 3 and 4, the DualShock 4 at 4 and 5, and the
 * Xbox profiles carry no HID rumble report at all because their rumble arrives through the XUSB
 * companion. Decoding them here from a table of per-profile offsets is what misread a DualSense's
 * rumble as its headphone volume, and what made every profile but one report the wrong motors.
 *
 * Layout must match DuoHid.h's DuoHidOutputReport.
 */
typedef struct _DuoHidOutputReport_t {
  ULONG size;  // sizeof(DuoHidOutputReport), as the bridge that produced this report defines it
  UCHAR source;  // DUO_HID_OUTPUT_SOURCE_*
  UCHAR reportId;  // the HID report id, or 0 when the report carries none
  USHORT reserved;
  ULONG dataSize;
  const UCHAR *data;  // the report bytes without the report id byte, valid only for the call
  ULONG validFields;  // DUO_HID_OUTPUT_MOTOR_* bits
  float leftMotor;  // 0.0..1.0 when DUO_HID_OUTPUT_MOTOR_LEFT is set
  float rightMotor;  // 0.0..1.0 when DUO_HID_OUTPUT_MOTOR_RIGHT is set
} DuoHidOutputReport_t;

/**
 * @brief Receives an output report from a DuoHid controller.
 *
 * @param context The context.
 * @param report The report, valid only for the duration of the call.
 */
typedef void(CALLBACK *DuoHid_OutputCallback_t)(void *context, const DuoHidOutputReport_t *report);

  /**
   * @brief Button bit positions for DuoHidGamepadState_t::buttons.
   *
   * These are HIDMaestro's HMButton positions, not XInput's wButtons mask. The per-profile buttonMap in
   * the profile JSON is written against these indices, so substituting XInput's bit numbers would land
   * every button on the wrong control.
   */
  #define DUO_HID_BUTTON_A (1u << 0)
  #define DUO_HID_BUTTON_B (1u << 1)
  #define DUO_HID_BUTTON_X (1u << 2)
  #define DUO_HID_BUTTON_Y (1u << 3)
  #define DUO_HID_BUTTON_LEFT_BUMPER (1u << 4)
  #define DUO_HID_BUTTON_RIGHT_BUMPER (1u << 5)
  #define DUO_HID_BUTTON_BACK (1u << 6)
  #define DUO_HID_BUTTON_START (1u << 7)
  #define DUO_HID_BUTTON_LEFT_STICK (1u << 8)
  #define DUO_HID_BUTTON_RIGHT_STICK (1u << 9)
  #define DUO_HID_BUTTON_GUIDE (1u << 10)
  #define DUO_HID_BUTTON_TOUCHPAD (1u << 11)
  #define DUO_HID_BUTTON_SHARE (1u << 12)
  #define DUO_HID_BUTTON_RIGHT_PADDLE (1u << 13)
  #define DUO_HID_BUTTON_LEFT_PADDLE (1u << 14)
  #define DUO_HID_BUTTON_MISC1 (1u << 15)
  #define DUO_HID_BUTTON_RIGHT_PADDLE2 (1u << 16)
  #define DUO_HID_BUTTON_LEFT_PADDLE2 (1u << 17)

/**
 * @brief One controller frame in the form DuoHid accepts.
 *
 * Analog values are normalized to 0.0..1.0, with 0.5 at rest for the sticks and 0.0 released for the
 * triggers. DuoHid scales each one into the range the profile's descriptor actually declares, so a
 * 10-bit Xbox trigger and a 16-bit stick are fed the same way.
 *
 * `hat` is 0 for neutral, otherwise the octant clockwise from north: 1 = up, 3 = right, 5 = down,
 * 7 = left, with the diagonals on the even values.
 *
 * Layout must match DuoHid.h's DuoHidGamepadState.
 */
typedef struct _DuoHidGamepadState_t {
  float leftStickX;
  float leftStickY;
  float rightStickX;
  float rightStickY;
  float leftTrigger;
  float rightTrigger;
  ULONG hat;
  ULONG buttons;

  /**
   * The motion sensors, in the counts the pad's own sensor reports: a DualShock 4 or DualSense carries
   * 8192 counts for an accelerometer at 1 g, and 16 counts for a gyroscope at one degree per second.
   *
   * The client sends m/s^2 and deg/s, so the conversion to the pad's counts belongs here, where which
   * family is being presented is known, and DuoHid's job stays placing a count at the byte this
   * controller's profile says that count lives at.
   */
  short gyroPitch;
  short gyroYaw;
  short gyroRoll;
  short accelX;
  short accelY;
  short accelZ;

  /**
   * The battery, in the pad's own terms rather than a percentage.
   *
   * `batteryLevel` is the charge on the scale this family's pads use - 0 to 10 - and the bridge renders
   * it through the table or reserved values the controller's profile declares for its battery byte, with
   * `batteryCharging`, `batteryFull` and `headphonesConnected` feeding the state bits packed in that
   * byte. A virtual pad has no cell, so what is stated here is exactly what the pad will report, and
   * byte zero - what an unwritten battery byte is - is read by a Sony pad's consumers as a cell that is
   * nearly flat.
   */
  unsigned char batteryLevel;
  unsigned char batteryCharging;
  unsigned char batteryFull;
  unsigned char headphonesConnected;

  /**
   * The touchpad contacts, in the pad's own touchpad space: 1920 x 943 for the pads that have one.
   *
   * Only the records this controller's profile declares reach the wire, in declaration order. A record
   * whose Active bit is clear is written by the bridge as lifted, which is the difference between a
   * touchpad nobody is touching and one that reads as a finger pressed at its top-left corner.
   */
  ULONG touchpadFinger0Active;
  ULONG touchpadFinger0X;
  ULONG touchpadFinger0Y;
  ULONG touchpadFinger1Active;
  ULONG touchpadFinger1X;
  ULONG touchpadFinger1Y;
  ULONG touchpadFinger2Active;
  ULONG touchpadFinger2X;
  ULONG touchpadFinger2Y;
  ULONG touchpadFinger3Active;
  ULONG touchpadFinger3X;
  ULONG touchpadFinger3Y;
} DuoHidGamepadState_t;

/**
 * @brief Initializes the DuoHid library.
 * @returns S_OK if the initialization was successful.
 */
WINUSERAPI HRESULT WINAPI DuoHid_Initialize();

/**
 * @brief Uninitializes the DuoHid library.
 * @returns S_OK if the uninitialization was successful.
 */
WINUSERAPI HRESULT WINAPI DuoHid_Uninitialize();

/**
 * @brief Creates a new Duo controller from a HIDMaestro profile, restricted to a session.
 * @param profileId The HIDMaestro profile id.
 * @param sessionId The terminal session the device is restricted to.
 * @param outputCallback Receives output reports. May be NULL.
 * @param outputCallbackContext The callback context.
 * @param controller Receives the created controller.
 * @returns S_OK if the controller was created successfully.
 */
WINUSERAPI HRESULT WINAPI DuoHid_CreateController(const wchar_t *profileId, ULONG sessionId, DuoHid_OutputCallback_t outputCallback, void *outputCallbackContext, void **controller);

/**
 * @brief Removes a Duo controller.
 * @param controller The controller to remove.
 * @returns S_OK if the controller was removed successfully.
 */
WINUSERAPI HRESULT WINAPI DuoHid_RemoveController(void *controller);

/**
 * @brief Submits one controller frame.
 *
 * The frame is semantic, not a wire format. DuoHid encodes it into the report layout the controller's
 * own HIDMaestro profile declares, and for Xbox-family profiles into the GIP payload the XUSB companion
 * serves to XInput. This used to take raw bytes in a fixed layout, which is what let a retired
 * DuoController report reach a HIDMaestro descriptor whose first six fields are axes.
 *
 * @param controller The controller to submit the frame to.
 * @param state The frame.
 * @returns S_OK if the frame was submitted.
 */
WINUSERAPI HRESULT WINAPI DuoHid_SubmitState(void *controller, const DuoHidGamepadState_t *state);

/**
 * @brief Reports the size of the controller frame as the loaded DuoHid.dll defines it.
 *
 * A frame is a struct handed over as a pointer, so a bridge and a consumer that disagree about its
 * layout do not fail: the bridge reads fields that are not there. This is asked for once, at load,
 * where a mismatch can be named.
 */
WINUSERAPI HRESULT WINAPI DuoHid_GetGamepadStateSize(ULONG *sizeOut);
#endif

namespace platf {
  using namespace std::literals;

  thread_local HDESK _lastKnownInputDesktop = nullptr;

  constexpr touch_port_t target_touch_port {
    0,
    0,
    65535,
    65535
  };

  constexpr float duo_earth_gravity = 9.80665f;

  /**
   * @brief The touchpad size the PlayStation pads report, in the units their touch records carry.
   *
   * A DualShock 4 and a DualSense describe a contact anywhere on the pad inside a 1920 x 943 space. The
   * client sends normalized coordinates, so this is where they become pad coordinates.
   */
  constexpr float duo_touchpad_width = 1920.0f;
  constexpr float duo_touchpad_height = 943.0f;

  /**
   * @brief Converts an accelerometer reading to the counts these pads report.
   *
   * @param meters_per_second_squared The acceleration the client reported, in m/s^2.
   * @return The count in the range the pad's own accelerometer field carries.
   */
  static int32_t duo_accel_counts(float meters_per_second_squared) {
    return static_cast<int32_t>((meters_per_second_squared / duo_earth_gravity) * 8192.0f);
  }

  /**
   * @brief Converts a gyroscope reading to the counts these pads report.
   *
   * @param degrees_per_second The rotation rate the client reported, in deg/s.
   * @return The count in the range the pad's own gyroscope field carries.
   */
  static int32_t duo_gyro_counts(float degrees_per_second) {
    return static_cast<int32_t>(degrees_per_second * (1024.0f / 64.0f));
  }

  /**
   * @brief Places one motion reading in a controller frame, clamped to what the pad can carry.
   *
   * The conversion happens here rather than in the bridge on purpose: m/s^2 and deg/s are the units the
   * client uses, counts are the units this controller's profile declares, and DuoHid's job is only to put
   * a count at the byte the profile says that count lives at.
   *
   * @param state The frame to write.
   * @param counts The converted component values.
   * @param first The frame field to write first into.
   * @param second The frame field to write second into.
   * @param third The frame field to write third into.
   */
  static void duo_put_motion(DuoHidGamepadState_t &state, int32_t x, int32_t y, int32_t z, short DuoHidGamepadState_t::*first, short DuoHidGamepadState_t::*second, short DuoHidGamepadState_t::*third) {
    state.*first = (short) std::clamp(x, (int32_t) INT16_MIN, (int32_t) INT16_MAX);
    state.*second = (short) std::clamp(y, (int32_t) INT16_MIN, (int32_t) INT16_MAX);
    state.*third = (short) std::clamp(z, (int32_t) INT16_MIN, (int32_t) INT16_MAX);
  }

  struct gamepad_context_t {
    // The DuoController handle
    void *gp;

    // The feedback queue used to report back vibration
    feedback_queue_t feedback_queue;

    // The controller type
    DUO_CONTROLLER_TYPE type;

    // The last frame submitted, held so an unchanged state can be skipped and so a newly allocated
    // controller can be re-submitted in its resting state.
    DuoHidGamepadState_t state;

    // The client relative index
    uint8_t client_relative_index;

    // The last reported rumble motor states
    gamepad_feedback_msg_t last_rumble;

    /**
     * The touch contacts this controller is holding, as the client's pointer id mapped to a touch record
     * of this pad. A DualShock 4 and a DualSense each report two contacts, which is why only records 0
     * and 1 are ever handed out.
     */
    std::map<uint32_t, uint8_t> pointer_id_map;

    // The touch record slots still free, as a bitmask: bit 0 for record 0, bit 1 for record 1
    uint8_t available_pointers = 0;
  };

  /// <summary>
  /// Maps a Duo controller type to the HIDMaestro profile that presents the same hardware.
  ///
  /// The profile ids are the ones whose VID/PID match what DuoController.inf installed
  /// (054C:0DF2 DualSense Edge, 054C:05C4 DualShock 4 v1), so a session sees the same device
  /// identity it saw from the driver this replaces.
  /// </summary>
  static const wchar_t *duo_profile_id_for_type(DUO_CONTROLLER_TYPE type) {
    switch (type) {
      case DuoControllerTypeDualShock4:
        return L"dualshock-4-v1";
      case DuoControllerTypeDualSense:
        return L"dualsense";
      case DuoControllerTypeDualSenseEdge:
        return L"dualsense-edge";
      case DuoControllerTypeXbox:
      default:
        return L"xbox-360-wired";
    }
  }

  class DuoHid_t {
  public:
    /**
     * @brief Initializes the DuoHid helper class.
     * @returns 0 if the initialization was successful.
     */
    int init() {
      // Load the DuoHid.dll module
      mDuoHid = LoadLibraryA("DuoHid.dll");

      // We managed to load the DuoHid.dll module
      if (mDuoHid == NULL) {
        BOOST_LOG(fatal) << "DuoHid library failed to load!"sv;
        return -1;
      }

      // Get pointers to the DuoHid.dll functions
      fnDuoHid_Initialize = (decltype(DuoHid_Initialize) *) GetProcAddress(mDuoHid, "DuoHid_Initialize");
      fnDuoHid_Uninitialize = (decltype(DuoHid_Uninitialize) *) GetProcAddress(mDuoHid, "DuoHid_Uninitialize");
      fnDuoHid_CreateController = (decltype(DuoHid_CreateController) *) GetProcAddress(mDuoHid, "DuoHid_CreateController");
      fnDuoHid_RemoveController = (decltype(DuoHid_RemoveController) *) GetProcAddress(mDuoHid, "DuoHid_RemoveController");
      fnDuoHid_SubmitState = (decltype(DuoHid_SubmitState) *) GetProcAddress(mDuoHid, "DuoHid_SubmitState");
      fnDuoHid_GetGamepadStateSize = (decltype(DuoHid_GetGamepadStateSize) *) GetProcAddress(mDuoHid, "DuoHid_GetGamepadStateSize");

      // Initialize the DuoHid API
      if (fnDuoHid_Initialize == NULL || fnDuoHid_Uninitialize == NULL || fnDuoHid_CreateController == NULL || fnDuoHid_RemoveController == NULL || fnDuoHid_SubmitState == NULL || fnDuoHid_GetGamepadStateSize == NULL) {
        // We failed to load the DuoHid library
        BOOST_LOG(fatal) << "DuoHid library is unsupported!"sv;
        return -1;
      }

      // The controller frame is a struct passed as a pointer, so a bridge and a consumer built against
      // different layouts of it do not fail in any way either side can see: the bridge reads fields that
      // are not there, and a controller answers with the previous frame. Ask the bridge what it built
      // and refuse the pair here, where the mismatch can be named, rather than shipping a session whose
      // gamepad half-works.
      ULONG frameSize = 0;
      if (FAILED(fnDuoHid_GetGamepadStateSize(&frameSize)) || frameSize != sizeof(DuoHidGamepadState_t)) {
        BOOST_LOG(fatal) << "DuoHid.dll and this build disagree about the controller frame: the bridge is "
                         << frameSize << " bytes, this build is " << sizeof(DuoHidGamepadState_t) << " bytes"sv;
        return -1;
      }

      // Probe DuoHid during startup so we can show an error in the UI *before* a stream starts.
      auto status = fnDuoHid_Initialize();
      if (FAILED(status)) {
        // We failed to initialize the DuoHid library
        BOOST_LOG(fatal) << "DuoHid library failed to initialize! " << util::hex(status).to_string_view();
        return -1;
      }

      // The session this process runs in. Every controller is restricted to it, so one user's devices
      // are not visible to another session on the same machine - the isolation the DuoController
      // driver used to apply from kernel mode.
      DWORD session_id = 0;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
        BOOST_LOG(fatal) << "Could not determine the current session id!"sv;
        return -1;
      }
      mSessionId = session_id;

      // Initialize the gamepad array
      gamepads.resize(MAX_GAMEPADS);

      // Return success
      return 0;
    }

    /**
     * @brief Allocates a new virtual gamepad.
     * @param id The gamepad index.
     * @param feedback_queue The feedback queue that will receive rumble events.
     * @param gp_type The type of gamepad.
     * @returns 0 if the gamepad was successfully allocated.
     */
    int alloc_gamepad_internal(const gamepad_id_t &id, feedback_queue_t &feedback_queue, DUO_CONTROLLER_TYPE gp_type) {
      // Cast the gamepad structure
      auto &gamepad = gamepads[id.globalIndex];

      // Ensure the slot isn't already in use
      assert(!gamepad.gp);

      // Set the gamepad type
      gamepad.type = gp_type;

      // Assign the client relative index
      gamepad.client_relative_index = id.clientRelativeIndex;

      // Create the virtual gamepad, restricted to this process's session.
      //
      // The gamepad itself is passed as the callback context: HIDMaestro's output callback carries no
      // controller handle, so the context is how an output report is attributed to a slot. The
      // gamepads vector is sized once in init(), so this pointer stays valid.
      const wchar_t *profile_id = duo_profile_id_for_type(gamepad.type);
      auto status = fnDuoHid_CreateController ? fnDuoHid_CreateController(profile_id, mSessionId, &duo_output_cb, &gamepad, &gamepad.gp) : E_FAIL;
      if (FAILED(status)) {
        BOOST_LOG(error) << "Could not create controller: " << util::hex(status).to_string_view();
        return -1;
      }

      // Put the controller into its resting state and submit that once, so the device reports a real
      // idle gamepad from the moment it appears rather than whatever the shared section happened to
      // hold: sticks centred, triggers released, hat neutral, no buttons, and the motion sensors at the
      // reading a pad resting on a table gives - one gravity acting along the axis pointing up through
      // it, no rotation. Touch records are left clear, which the bridge writes as lifted: a touchpad
      // nobody is touching must read as nobody touching it, not as a finger pressed at its top-left
      // corner.
      gamepad.state = DuoHidGamepadState_t {};
      gamepad.state.leftStickX = gamepad.state.leftStickY = 0.5f;
      gamepad.state.rightStickX = gamepad.state.rightStickY = 0.5f;

      // A virtual pad has no cell, and leaving its battery byte unwritten is not a neutral choice: a
      // DualShock 4 or DualSense report at level 0 reads as a nearly flat cell, so every shell, launcher
      // and game that shows the charge would show this pad dying. The charge stated here is the charge the
      // virtual pad this path replaces stated - DuoController/DuoController.c gave its pad PowerPercent 10
      // with PowerState Charging - and it comes from duo_battery.h, so the tests and the lab probe measure
      // the same values this path puts on the wire. A client that reads the charge off the pad it is
      // holding replaces it with what it measured, in gamepad_battery() below.
      //
      // The full bit is held clear deliberately. A Sony report packs one power state, not a set of flags,
      // into the bits above the level: DuoController/DUOCONTROLLER.H names that nibble's values as
      // Discharging 0x0, Charging 0x1, Complete 0x2, AbnormalVoltage 0xA, AbnormalTemperature 0xB and
      // ChargingError 0xF, and says the level is a charge only in the Discharging and Charging states.
      // Naming charging and full together writes 0x3, which that list has no entry for, and a consumer
      // that cannot name the state has no percentage to show - the outside view of a charge reported 0%.
      constexpr auto rest = duo_battery_rest_fields();
      gamepad.state.batteryLevel = rest.level;
      gamepad.state.batteryCharging = rest.charging;
      gamepad.state.batteryFull = rest.full;

      if (gamepad.type != DuoControllerTypeXbox) {
        duo_put_motion(gamepad.state, duo_accel_counts(0.0f), duo_accel_counts(duo_earth_gravity), duo_accel_counts(0.0f), &DuoHidGamepadState_t::accelX, &DuoHidGamepadState_t::accelY, &DuoHidGamepadState_t::accelZ);
        duo_put_motion(gamepad.state, 0, 0, 0, &DuoHidGamepadState_t::gyroPitch, &DuoHidGamepadState_t::gyroYaw, &DuoHidGamepadState_t::gyroRoll);

        // A pad reports its touchpad and motion sensors only if the client is asked for them, so ask at
        // the rate the pad itself reports them at and reserve the two contacts this pad can carry.
        gamepad.available_pointers = 0x3;
        gamepad.pointer_id_map.clear();
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(gamepad.client_relative_index, LI_MOTION_TYPE_ACCEL, 100));
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(gamepad.client_relative_index, LI_MOTION_TYPE_GYRO, 100));
      }

      SendState(id.globalIndex, gamepad.state);

      // Keep track of the feedback queue so we can report future rumble events
      gamepad.feedback_queue = std::move(feedback_queue);

      // Gamepad allocated successfully
      return 0;
    }

    /**
     * @brief Points an allocated virtual gamepad at the feedback queue of a new client.
     * @param nr The gamepad index.
     * @param feedback_queue The feedback queue that will receive rumble events.
     * @returns 0 if the gamepad was rebound.
     */
    int rebind_gamepad(int nr, feedback_queue_t &feedback_queue) {
      // Cast the gamepad structure
      auto &gamepad = gamepads[nr];

      // The gamepad has not been allocated
      if (!gamepad.gp) {
        return -1;
      }

      // Rumble and motion events for this controller now go to the reconnected client
      gamepad.feedback_queue = std::move(feedback_queue);

      // Gamepad rebound successfully
      return 0;
    }

    /**
     * @brief Frees the given virtual gamepad.
     * @param nr The gamepad index.
     */
    void free_target(int nr) {
      // Cast the gamepad structure
      auto &gamepad = gamepads[nr];

      // The gamepad has been initialized
      if (gamepad.gp) {
        // Remove the virtual gamepad
        auto status = fnDuoHid_RemoveController ? fnDuoHid_RemoveController(gamepad.gp) : E_FAIL;
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Could not remove controller: " << util::hex(status).to_string_view();
        }

        // Reset the internal handle
        gamepad.gp = NULL;
      }
    }

    /**
     * @brief Submits one controller frame.
     * @param nr The gamepad index.
     * @param state The frame, in the semantic form DuoHid encodes against the profile's descriptor.
     */
    void SendState(int nr, const DuoHidGamepadState_t &state) {
      // Cast the gamepad structure
      auto &gamepad = gamepads[nr];

      // The gamepad has been initialized
      if (gamepad.gp) {
        auto status = fnDuoHid_SubmitState ? fnDuoHid_SubmitState(gamepad.gp, &state) : E_FAIL;
        if (FAILED(status)) {
          BOOST_LOG(error) << "Could not submit controller state: " << util::hex(status).to_string_view();
        }
      }
    }

    /**
     * @brief Destroys the DuoController helper class.
     */
    ~DuoHid_t() {
      // Iterate all gamepads
      for (auto &gp : gamepads) {
        // Skip gamepads that aren't in use
        if (gp.gp) {
          // We have access to the DuoController module exports
          if (fnDuoHid_RemoveController != NULL) {
            // Remove the controller
            fnDuoHid_RemoveController(gp.gp);
          }

          // Reset the controller handle
          gp.gp = NULL;
        }
      }

      // We have access to the DuoController module exports
      if (fnDuoHid_Uninitialize != NULL) {
        // Uninitialize the DuoController module
        fnDuoHid_Uninitialize();
      }

      // We mapped the DuoController module
      if (mDuoHid != NULL) {
        // Unmap the DuoController module
        FreeLibrary(mDuoHid);

        // Reset the module handle
        mDuoHid = NULL;

        // Reset the function pointers
        fnDuoHid_Initialize = NULL;
        fnDuoHid_Uninitialize = NULL;
        fnDuoHid_CreateController = NULL;
        fnDuoHid_RemoveController = NULL;
        fnDuoHid_SubmitState = NULL;
      }
    }

    // The virtual gamepad vector
    std::vector<gamepad_context_t> gamepads;

  private:
    // The DuoHid module handle
    HMODULE mDuoHid;

    // The DuoHid module exports
    decltype(DuoHid_Initialize) *fnDuoHid_Initialize;
    decltype(DuoHid_Uninitialize) *fnDuoHid_Uninitialize;
    decltype(DuoHid_CreateController) *fnDuoHid_CreateController;
    decltype(DuoHid_RemoveController) *fnDuoHid_RemoveController;
    decltype(DuoHid_SubmitState) *fnDuoHid_SubmitState;
    decltype(DuoHid_GetGamepadStateSize) *fnDuoHid_GetGamepadStateSize;

    // The terminal session every controller is restricted to
    DWORD mSessionId;

    /**
     * @brief Receives an output report and raises the corresponding rumble feedback.
     *
     * DuoHid applies this controller's profile to its own output report and hands over the motor values
     * already parsed, because which byte of an output report carries which motor is a property of the
     * profile. A DualSense and a DualShock 4 disagree about that, and a report that is not rumble at all
     * - a feature read, an LED change - arrives through the same callback carrying no motors.
     *
     * The motors arrive as 0.0 to 1.0, the scale the pad's own output report expresses them in, and are
     * raised as the pair of 16-bit values the client protocol carries: the large motor as low frequency,
     * the small motor as high frequency.
     *
     * @param context The gamepad this controller was created for.
     * @param report The output report, valid only for the duration of this call.
     */
    static void CALLBACK duo_output_cb(void *context, const DuoHidOutputReport_t *report) {
      // Cast the gamepad this report belongs to
      auto *gp = reinterpret_cast<gamepad_context_t *>(context);
      if (gp == NULL || report == NULL) {
        return;
      }

      // A report from a bridge this file was not written against is not a report with no motors in it;
      // it is a mismatch, and the two sizes have to agree before any field of it can be read.
      if (report->size != sizeof(DuoHidOutputReport_t)) {
        BOOST_LOG(warning) << "DuoHid handed an output report of "sv << report->size
                           << " bytes to a build that expects "sv << sizeof(DuoHidOutputReport_t);
        return;
      }

      // A report with no motors in it is not an error - feature reads and configuration writes arrive
      // through the same callback and simply carry nothing to act on.
      constexpr ULONG duoMotors = DUO_HID_OUTPUT_MOTOR_LEFT | DUO_HID_OUTPUT_MOTOR_RIGHT;
      if ((report->validFields & duoMotors) != duoMotors) {
        return;
      }

      // Scale the motor values from 0.0~1.0 to 0~65535
      auto to_motor = [](float value) -> uint16_t {
        if (value <= 0.0f) {
          return 0;
        }
        if (value >= 1.0f) {
          return UINT16_MAX;
        }
        return static_cast<uint16_t>(value * 65535.0f + 0.5f);
      };
      uint16_t low = to_motor(report->rightMotor);
      uint16_t high = to_motor(report->leftMotor);

      // Don't waste bandwidth reporting the same event over and over
      if (low != gp->last_rumble.data.rumble.highfreq || high != gp->last_rumble.data.rumble.lowfreq) {
        // Queue a rumble feedback message
        gamepad_feedback_msg_t msg = gamepad_feedback_msg_t::make_rumble(gp->client_relative_index, high, low);
        gp->feedback_queue->raise(msg);
        gp->last_rumble = msg;
      }
    }
  };

  struct input_raw_t {
    ~input_raw_t() {
      delete duo;
    }

    DuoHid_t *duo;

    /**
     * @brief The session's terminal input devices, written to instead of injected at.
     *
     * A Duo session has a keyboard and a mouse of its own, made by DuoRds on the terminal input bus, and
     * this channel is how a client's events reach them. It answers `false` when the session has no such
     * devices, which is when the `SendInput()` paths below take over.
     */
    duo_input_channel_t duo_input {};

    decltype(CreateSyntheticPointerDevice) *fnCreateSyntheticPointerDevice;
    decltype(InjectSyntheticPointerInput) *fnInjectSyntheticPointerInput;
    decltype(DestroySyntheticPointerDevice) *fnDestroySyntheticPointerDevice;
  };

  input_t input() {
    input_t result {new input_raw_t {}};
    auto &raw = *(input_raw_t *) result.get();

    raw.duo = new DuoHid_t {};
    if (raw.duo->init()) {
      delete raw.duo;
      raw.duo = nullptr;
    }

    // Get pointers to virtual touch/pen input functions (Win10 1809+)
    raw.fnCreateSyntheticPointerDevice = (decltype(CreateSyntheticPointerDevice) *) GetProcAddress(GetModuleHandleA("user32.dll"), "CreateSyntheticPointerDevice");
    raw.fnInjectSyntheticPointerInput = (decltype(InjectSyntheticPointerInput) *) GetProcAddress(GetModuleHandleA("user32.dll"), "InjectSyntheticPointerInput");
    raw.fnDestroySyntheticPointerDevice = (decltype(DestroySyntheticPointerDevice) *) GetProcAddress(GetModuleHandleA("user32.dll"), "DestroySyntheticPointerDevice");

    // Ask for the session's input channel now rather than at the first keypress, so the log says at startup
    // which way this session's keyboard and mouse events will travel. A session whose devices are not laid
    // out yet is not a failure: the channel asks again, and until it succeeds the events are injected.
    raw.duo_input.connect();

    return result;
  }

#ifdef SUNSHINE_TESTS
  duo_input_channel_t *duo_input_channel_for_tests(input_t &input) {
    auto &raw = *(input_raw_t *) input.get();
    return &raw.duo_input;
  }
#endif

  /**
   * @brief Calls SendInput() and switches input desktops if required.
   * @param i The `INPUT` struct to send.
   */
  void send_input(INPUT &i) {
  retry:
    auto send = SendInput(1, &i, sizeof(INPUT));
    if (send != 1) {
      auto hDesk = syncThreadDesktop();
      if (_lastKnownInputDesktop != hDesk) {
        _lastKnownInputDesktop = hDesk;
        goto retry;
      }
      BOOST_LOG(error) << "Couldn't send input"sv;
    }
  }

  /**
   * @brief Calls InjectSyntheticPointerInput() and switches input desktops if required.
   * @details Must only be called if InjectSyntheticPointerInput() is available.
   * @param input The global input context.
   * @param device The synthetic pointer device handle.
   * @param pointerInfo An array of `POINTER_TYPE_INFO` structs.
   * @param count The number of elements in `pointerInfo`.
   * @return true if input was successfully injected.
   */
  bool inject_synthetic_pointer_input(input_raw_t *input, HSYNTHETICPOINTERDEVICE device, const POINTER_TYPE_INFO *pointerInfo, UINT32 count) {
  retry:
    if (!input->fnInjectSyntheticPointerInput(device, pointerInfo, count)) {
      auto hDesk = syncThreadDesktop();
      if (_lastKnownInputDesktop != hDesk) {
        _lastKnownInputDesktop = hDesk;
        goto retry;
      }
      return false;
    }
    return true;
  }

  void abs_mouse(input_t &input, const touch_port_t &touch_port, float x, float y) {
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags =
      MOUSEEVENTF_MOVE |
      MOUSEEVENTF_ABSOLUTE |

      // MOUSEEVENTF_VIRTUALDESK maps to the entirety of the desktop rather than the primary desktop
      MOUSEEVENTF_VIRTUALDESK;

    auto scaled_x = std::lround((x + touch_port.offset_x) * ((float) target_touch_port.width / (float) touch_port.width));
    auto scaled_y = std::lround((y + touch_port.offset_y) * ((float) target_touch_port.height / (float) touch_port.height));

    // The scaling above is into the 0..65535 space the target touch port states, which is the same space a
    // mouse record places a pointer in, so one arithmetic serves both routes. Sending the pointer as the
    // session's mouse's own absolute motion also keeps it out of the pointer acceleration that a relative
    // record is measured through.
    auto &abs_raw = *(input_raw_t *) input.get();
    if(abs_raw.duo_input.pointer_motion((int32_t) scaled_x, (int32_t) scaled_y, true)) {
      return;
    }

    mi.dx = scaled_x;
    mi.dy = scaled_y;

    send_input(i);
  }

  void move_mouse(input_t &input, int deltaX, int deltaY) {
    auto &raw = *(input_raw_t *) input.get();
    if(raw.duo_input.pointer_motion(deltaX, deltaY, false)) {
      return;
    }

    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_MOVE;
    mi.dx = deltaX;
    mi.dy = deltaY;

    send_input(i);
  }

  void move_mouse(input_t &input, const touch_port_t & /*touch_port*/, int deltaX, int deltaY) {
    // SendInput relative motion is already measured in screen pixels, so the client surface the
    // deltas were taken from does not change them. The overload exists for backends that report
    // motion in raw device units.
    move_mouse(input, deltaX, deltaY);
  }

  std::optional<util::point_t> get_mouse_loc(input_t & /*input*/) {
    POINT p;
    if (!GetCursorPos(&p)) {
      return std::nullopt;
    }

    return util::point_t {
      (double) p.x,
      (double) p.y
    };
  }

  void button_mouse(input_t &input, int button, bool release) {
    auto &raw = *(input_raw_t *) input.get();
    if(raw.duo_input.pointer_button(button, release)) {
      return;
    }

    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    if (button == 1) {
      mi.dwFlags = release ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN;
    } else if (button == 2) {
      mi.dwFlags = release ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN;
    } else if (button == 3) {
      mi.dwFlags = release ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN;
    } else if (button == 4) {
      mi.dwFlags = release ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
      mi.mouseData = XBUTTON1;
    } else {
      mi.dwFlags = release ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
      mi.mouseData = XBUTTON2;
    }

    send_input(i);
  }

  void scroll(input_t &input, int distance) {
    auto &raw = *(input_raw_t *) input.get();
    if(raw.duo_input.pointer_wheel(distance, false)) {
      return;
    }

    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_WHEEL;
    mi.mouseData = distance;

    send_input(i);
  }

  void hscroll(input_t &input, int distance) {
    auto &raw = *(input_raw_t *) input.get();
    if(raw.duo_input.pointer_wheel(distance, true)) {
      return;
    }

    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_HWHEEL;
    mi.mouseData = distance;

    send_input(i);
  }

  void keyboard_update(input_t &input, uint16_t modcode, bool release, uint8_t flags, bool extended) {
    /**
     * @brief Whether this key can be stated as a scan code, which is what a keyboard device reports.
     *
     * The same test the `SendInput()` path below uses to decide between a scan code event and a virtual key
     * event, restated here because the decision has to be made before the key is routed. A key the client
     * says it normalized for some other layout must stay a virtual key event: mapping it through this host's
     * table would press a different key.
     */
    const bool client_normalized = !(flags & SS_KBE_FLAG_NON_NORMALIZED);
    const bool host_scancode = config::input.always_send_scancodes && modcode != VK_LWIN && modcode != VK_RWIN && modcode != VK_PAUSE;
    if(client_normalized || host_scancode) {
      auto &raw = *(input_raw_t *) input.get();

      bool written = false;
      std::string why;
      raw.duo_input.keyboard(modcode, release, extended, written, why);
      if(written) {
        return;
      }

      BOOST_LOG(debug) << "Virtual key " << (unsigned int) modcode << " could not be written to the session's keyboard: "sv << why
                       << ", so it is injected instead"sv;
    }

    INPUT i {};
    i.type = INPUT_KEYBOARD;
    auto &ki = i.ki;

    // If the client did not normalize this VK code to a US English layout, we can't accurately convert it to a scancode.
    // If we're set to always send scancodes, we will use the current keyboard layout to convert to a scancode. This will
    // assume the client and host have the same keyboard layout, but it's probably better than always using US English.
    if (!(flags & SS_KBE_FLAG_NON_NORMALIZED)) {
      // Mask off the extended key byte
      ki.wScan = VK_TO_SCANCODE_MAP[modcode & 0xFF];
    } else if (config::input.always_send_scancodes && modcode != VK_LWIN && modcode != VK_RWIN && modcode != VK_PAUSE) {
      // For some reason, MapVirtualKey(VK_LWIN, MAPVK_VK_TO_VSC) doesn't seem to work :/
      ki.wScan = MapVirtualKey(modcode, MAPVK_VK_TO_VSC);
    }

    // If we can map this to a scancode, send it as a scancode for maximum game compatibility.
    if (ki.wScan) {
      ki.dwFlags = KEYEVENTF_SCANCODE;
    } else {
      // If there is no scancode mapping or it's non-normalized, send it as a regular VK event.
      ki.wVk = modcode;
    }

    // https://docs.microsoft.com/en-us/windows/win32/inputdev/about-keyboard-input#keystroke-message-flags
    // A client that sends scancodes reports the extended-key flag itself. The table below covers
    // clients that do not report it.
    if (extended) {
      ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }

    switch (modcode) {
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
        ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        break;
      default:
        break;
    }

    if (release) {
      ki.dwFlags |= KEYEVENTF_KEYUP;
    }

    send_input(i);
  }

  struct client_input_raw_t: public client_input_t {
    client_input_raw_t(input_t &input) {
      global = (input_raw_t *) input.get();
    }

    ~client_input_raw_t() override {
      if (penRepeatTask) {
        task_pool.cancel(penRepeatTask);
      }
      if (touchRepeatTask) {
        task_pool.cancel(touchRepeatTask);
      }

      if (pen) {
        global->fnDestroySyntheticPointerDevice(pen);
      }
      if (touch) {
        global->fnDestroySyntheticPointerDevice(touch);
      }
    }

    input_raw_t *global;

    // Device state and handles for pen and touch input must be stored in the per-client
    // input context, because each connected client may be sending their own independent
    // pen/touch events. To maintain separation, we expose separate pen and touch devices
    // for each client.

    HSYNTHETICPOINTERDEVICE pen {};
    POINTER_TYPE_INFO penInfo {};
    thread_pool_util::ThreadPool::task_id_t penRepeatTask {};

    HSYNTHETICPOINTERDEVICE touch {};
    POINTER_TYPE_INFO touchInfo[10] {};
    UINT32 activeTouchSlots {};
    thread_pool_util::ThreadPool::task_id_t touchRepeatTask {};
  };

  /**
   * @brief Allocates a context to store per-client input data.
   * @param input The global input context.
   * @return A unique pointer to a per-client input data context.
   */
  std::unique_ptr<client_input_t> allocate_client_input_context(input_t &input) {
    return std::make_unique<client_input_raw_t>(input);
  }

  /**
   * @brief Compacts the touch slots into a contiguous block and updates the active count.
   * @details Since this swaps entries around, all slot pointers/references are invalid after compaction.
   * @param raw The client-specific input context.
   */
  void perform_touch_compaction(client_input_raw_t *raw) {
    // Windows requires all active touches be contiguous when fed into InjectSyntheticPointerInput().
    UINT32 i;
    for (i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
        // This is an empty slot. Look for a later entry to move into this slot.
        for (UINT32 j = i + 1; j < ARRAYSIZE(raw->touchInfo); j++) {
          if (raw->touchInfo[j].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
            std::swap(raw->touchInfo[i], raw->touchInfo[j]);
            break;
          }
        }

        // If we didn't find anything, we've reached the end of active slots.
        if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
          break;
        }
      }
    }

    // Update the number of active touch slots
    raw->activeTouchSlots = i;
  }

  /**
   * @brief Gets a pointer slot by client-relative pointer ID, claiming a new one if necessary.
   * @param raw The raw client-specific input context.
   * @param pointerId The client's pointer ID.
   * @param eventType The LI_TOUCH_EVENT value from the client.
   * @return A pointer to the slot entry.
   */
  POINTER_TYPE_INFO *pointer_by_id(client_input_raw_t *raw, uint32_t pointerId, uint8_t eventType) {
    // Compact active touches into a single contiguous block
    perform_touch_compaction(raw);

    // Try to find a matching pointer ID
    for (UINT32 i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerId == pointerId && raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
        if (eventType == LI_TOUCH_EVENT_DOWN && (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT)) {
          BOOST_LOG(warning) << "Pointer "sv << pointerId << " already down. Did the client drop an up/cancel event?"sv;
        }

        return &raw->touchInfo[i];
      }
    }

    if (eventType != LI_TOUCH_EVENT_HOVER && eventType != LI_TOUCH_EVENT_DOWN) {
      BOOST_LOG(warning) << "Unexpected new pointer "sv << pointerId << " for event "sv << (uint32_t) eventType << ". Did the client drop a down/hover event?"sv;
    }

    // If there was none, grab an unused entry and increment the active slot count
    for (UINT32 i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
        raw->touchInfo[i].touchInfo.pointerInfo.pointerId = pointerId;
        raw->activeTouchSlots = i + 1;
        return &raw->touchInfo[i];
      }
    }

    return nullptr;
  }

  /**
   * @brief Populate common `POINTER_INFO` members shared between pen and touch events.
   * @param pointerInfo The pointer info to populate.
   * @param touchPort The current viewport for translating to screen coordinates.
   * @param eventType The type of touch/pen event.
   * @param x The normalized 0.0-1.0 X coordinate.
   * @param y The normalized 0.0-1.0 Y coordinate.
   */
  void populate_common_pointer_info(POINTER_INFO &pointerInfo, const touch_port_t &touchPort, uint8_t eventType, float x, float y) {
    switch (eventType) {
      case LI_TOUCH_EVENT_HOVER:
        pointerInfo.pointerFlags &= ~POINTER_FLAG_INCONTACT;
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE;
        pointerInfo.ptPixelLocation.x = x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_DOWN:
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN;
        pointerInfo.ptPixelLocation.x = x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_UP:
        // We expect to get another LI_TOUCH_EVENT_HOVER if the pointer remains in range
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_UP;
        break;
      case LI_TOUCH_EVENT_MOVE:
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
        pointerInfo.ptPixelLocation.x = x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_CANCEL:
      case LI_TOUCH_EVENT_CANCEL_ALL:
        // If we were in contact with the touch surface at the time of the cancellation,
        // we'll set POINTER_FLAG_UP, otherwise set POINTER_FLAG_UPDATE.
        if (pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) {
          pointerInfo.pointerFlags |= POINTER_FLAG_UP;
        } else {
          pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        }
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_CANCELED;
        break;
      case LI_TOUCH_EVENT_HOVER_LEAVE:
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        break;
      case LI_TOUCH_EVENT_BUTTON_ONLY:
        // On Windows, we can only pass buttons if we have an active pointer
        if (pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
          pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        }
        break;
      default:
        BOOST_LOG(warning) << "Unknown touch event: "sv << (uint32_t) eventType;
        break;
    }
  }

  // Active pointer interactions sent via InjectSyntheticPointerInput() seem to be automatically
  // cancelled by Windows if not repeated/updated within about a second. To avoid this, refresh
  // the injected input periodically.
  constexpr auto ISPI_REPEAT_INTERVAL = 50ms;

  /**
   * @brief Repeats the current touch state to avoid the interactions timing out.
   * @param raw The raw client-specific input context.
   */
  void repeat_touch(client_input_raw_t *raw) {
    if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to refresh virtual touch input: "sv << err;
    }

    raw->touchRepeatTask = task_pool.pushDelayed(repeat_touch, ISPI_REPEAT_INTERVAL, raw).task_id;
  }

  /**
   * @brief Repeats the current pen state to avoid the interactions timing out.
   * @param raw The raw client-specific input context.
   */
  void repeat_pen(client_input_raw_t *raw) {
    if (!inject_synthetic_pointer_input(raw->global, raw->pen, &raw->penInfo, 1)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to refresh virtual pen input: "sv << err;
    }

    raw->penRepeatTask = task_pool.pushDelayed(repeat_pen, ISPI_REPEAT_INTERVAL, raw).task_id;
  }

  /**
   * @brief Cancels all active touches.
   * @param raw The raw client-specific input context.
   */
  void cancel_all_active_touches(client_input_raw_t *raw) {
    // Cancel touch repeat callbacks
    if (raw->touchRepeatTask) {
      task_pool.cancel(raw->touchRepeatTask);
      raw->touchRepeatTask = nullptr;
    }

    // Compact touches to update activeTouchSlots
    perform_touch_compaction(raw);

    // If we have active slots, cancel them all
    if (raw->activeTouchSlots > 0) {
      for (UINT32 i = 0; i < raw->activeTouchSlots; i++) {
        populate_common_pointer_info(raw->touchInfo[i].touchInfo.pointerInfo, {}, LI_TOUCH_EVENT_CANCEL_ALL, 0.0f, 0.0f);
        raw->touchInfo[i].touchInfo.touchMask = TOUCH_MASK_NONE;
      }
      if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
        auto err = GetLastError();
        BOOST_LOG(warning) << "Failed to cancel all virtual touch input: "sv << err;
      }
    }

    // Zero all touch state
    std::memset(raw->touchInfo, 0, sizeof(raw->touchInfo));
    raw->activeTouchSlots = 0;
  }

  // These are edge-triggered pointer state flags that should always be cleared next frame
  constexpr auto EDGE_TRIGGERED_POINTER_FLAGS = POINTER_FLAG_DOWN | POINTER_FLAG_UP | POINTER_FLAG_CANCELED | POINTER_FLAG_UPDATE;

  /**
   * @brief Sends a touch event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param touch The touch event.
   */
  void touch_update(client_input_t *input, const touch_port_t &touch_port, const touch_input_t &touch) {
    auto raw = (client_input_raw_t *) input;

    // Bail if we're not running on an OS that supports virtual touch input
    if (!raw->global->fnCreateSyntheticPointerDevice || !raw->global->fnInjectSyntheticPointerInput || !raw->global->fnDestroySyntheticPointerDevice) {
      BOOST_LOG(warning) << "Touch input requires Windows 10 1809 or later"sv;
      return;
    }

    // If there's not already a virtual touch device, create one now
    if (!raw->touch) {
      if (touch.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
        BOOST_LOG(info) << "Creating virtual touch input device"sv;
        raw->touch = raw->global->fnCreateSyntheticPointerDevice(PT_TOUCH, ARRAYSIZE(raw->touchInfo), POINTER_FEEDBACK_DEFAULT);
        if (!raw->touch) {
          auto err = GetLastError();
          BOOST_LOG(warning) << "Failed to create virtual touch device: "sv << err;
          return;
        }
      } else {
        // No need to cancel anything if we had no touch input device
        return;
      }
    }

    // Cancel touch repeat callbacks
    if (raw->touchRepeatTask) {
      task_pool.cancel(raw->touchRepeatTask);
      raw->touchRepeatTask = nullptr;
    }

    // If this is a special request to cancel all touches, do that and return
    if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      cancel_all_active_touches(raw);
      return;
    }

    // Find or allocate an entry for this touch pointer ID
    auto pointer = pointer_by_id(raw, touch.pointerId, touch.eventType);
    if (!pointer) {
      BOOST_LOG(error) << "No unused pointer entries! Cancelling all active touches!"sv;
      cancel_all_active_touches(raw);
      pointer = pointer_by_id(raw, touch.pointerId, touch.eventType);
    }

    pointer->type = PT_TOUCH;

    auto &touchInfo = pointer->touchInfo;
    touchInfo.pointerInfo.pointerType = PT_TOUCH;

    // Populate shared pointer info fields
    populate_common_pointer_info(touchInfo.pointerInfo, touch_port, touch.eventType, touch.x, touch.y);

    touchInfo.touchMask = TOUCH_MASK_NONE;

    // Pressure and contact area only apply to in-contact pointers.
    //
    // The clients also pass distance and tool size for hovers, but Windows doesn't
    // provide APIs to receive that data.
    if (touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) {
      if (touch.pressureOrDistance != 0.0f) {
        touchInfo.touchMask |= TOUCH_MASK_PRESSURE;

        // Convert the 0.0f..1.0f float to the 0..1024 range that Windows uses
        touchInfo.pressure = (UINT32) (touch.pressureOrDistance * 1024);
      } else {
        // The default touch pressure is 512
        touchInfo.pressure = 512;
      }

      if (touch.contactAreaMajor != 0.0f && touch.contactAreaMinor != 0.0f) {
        // For the purposes of contact area calculation, we will assume the touches
        // are at a 45 degree angle if rotation is unknown. This will scale the major
        // axis value by width and height equally.
        float rotationAngleDegs = touch.rotation == LI_ROT_UNKNOWN ? 45 : touch.rotation;

        float majorAxisAngle = rotationAngleDegs * (M_PI / 180);
        float minorAxisAngle = majorAxisAngle + (M_PI / 2);

        // Estimate the contact rectangle
        float contactWidth = (std::cos(majorAxisAngle) * touch.contactAreaMajor) + (std::cos(minorAxisAngle) * touch.contactAreaMinor);
        float contactHeight = (std::sin(majorAxisAngle) * touch.contactAreaMajor) + (std::sin(minorAxisAngle) * touch.contactAreaMinor);

        // Convert into screen coordinates centered at the touch location and constrained by screen dimensions
        touchInfo.rcContact.left = std::max<LONG>(touch_port.offset_x, touchInfo.pointerInfo.ptPixelLocation.x - std::floor(contactWidth / 2));
        touchInfo.rcContact.right = std::min<LONG>(touch_port.offset_x + touch_port.width, touchInfo.pointerInfo.ptPixelLocation.x + std::ceil(contactWidth / 2));
        touchInfo.rcContact.top = std::max<LONG>(touch_port.offset_y, touchInfo.pointerInfo.ptPixelLocation.y - std::floor(contactHeight / 2));
        touchInfo.rcContact.bottom = std::min<LONG>(touch_port.offset_y + touch_port.height, touchInfo.pointerInfo.ptPixelLocation.y + std::ceil(contactHeight / 2));

        touchInfo.touchMask |= TOUCH_MASK_CONTACTAREA;
      }
    } else {
      touchInfo.pressure = 0;
      touchInfo.rcContact = {};
    }

    if (touch.rotation != LI_ROT_UNKNOWN) {
      touchInfo.touchMask |= TOUCH_MASK_ORIENTATION;
      touchInfo.orientation = touch.rotation;
    } else {
      touchInfo.orientation = 0;
    }

    if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to inject virtual touch input: "sv << err;
      return;
    }

    // Clear pointer flags that should only remain set for one frame
    touchInfo.pointerInfo.pointerFlags &= ~EDGE_TRIGGERED_POINTER_FLAGS;

    // If we still have an active touch, refresh the touch state periodically
    if (raw->activeTouchSlots > 1 || touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
      raw->touchRepeatTask = task_pool.pushDelayed(repeat_touch, ISPI_REPEAT_INTERVAL, raw).task_id;
    }
  }

  /**
   * @brief Sends a pen event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param pen The pen event.
   */
  void pen_update(client_input_t *input, const touch_port_t &touch_port, const pen_input_t &pen) {
    auto raw = (client_input_raw_t *) input;

    // Bail if we're not running on an OS that supports virtual pen input
    if (!raw->global->fnCreateSyntheticPointerDevice || !raw->global->fnInjectSyntheticPointerInput || !raw->global->fnDestroySyntheticPointerDevice) {
      BOOST_LOG(warning) << "Pen input requires Windows 10 1809 or later"sv;
      return;
    }

    // If there's not already a virtual pen device, create one now
    if (!raw->pen) {
      if (pen.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
        BOOST_LOG(info) << "Creating virtual pen input device"sv;
        raw->pen = raw->global->fnCreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
        if (!raw->pen) {
          auto err = GetLastError();
          BOOST_LOG(warning) << "Failed to create virtual pen device: "sv << err;
          return;
        }
      } else {
        // No need to cancel anything if we had no pen input device
        return;
      }
    }

    // Cancel pen repeat callbacks
    if (raw->penRepeatTask) {
      task_pool.cancel(raw->penRepeatTask);
      raw->penRepeatTask = nullptr;
    }

    raw->penInfo.type = PT_PEN;

    auto &penInfo = raw->penInfo.penInfo;
    penInfo.pointerInfo.pointerType = PT_PEN;
    penInfo.pointerInfo.pointerId = 0;

    // Populate shared pointer info fields
    populate_common_pointer_info(penInfo.pointerInfo, touch_port, pen.eventType, pen.x, pen.y);

    // Windows only supports a single pen button, so send all buttons as the barrel button
    if (pen.penButtons) {
      penInfo.penFlags |= PEN_FLAG_BARREL;
    } else {
      penInfo.penFlags &= ~PEN_FLAG_BARREL;
    }

    switch (pen.toolType) {
      default:
      case LI_TOOL_TYPE_PEN:
        penInfo.penFlags &= ~PEN_FLAG_ERASER;
        break;
      case LI_TOOL_TYPE_ERASER:
        penInfo.penFlags |= PEN_FLAG_ERASER;
        break;
      case LI_TOOL_TYPE_UNKNOWN:
        // Leave tool flags alone
        break;
    }

    penInfo.penMask = PEN_MASK_NONE;

    // Windows doesn't support hover distance, so only pass pressure/distance when the pointer is in contact
    if ((penInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) && pen.pressureOrDistance != 0.0f) {
      penInfo.penMask |= PEN_MASK_PRESSURE;

      // Convert the 0.0f..1.0f float to the 0..1024 range that Windows uses
      penInfo.pressure = (UINT32) (pen.pressureOrDistance * 1024);
    } else {
      // The default pen pressure is 0
      penInfo.pressure = 0;
    }

    if (pen.rotation != LI_ROT_UNKNOWN) {
      penInfo.penMask |= PEN_MASK_ROTATION;
      penInfo.rotation = pen.rotation;
    } else {
      penInfo.rotation = 0;
    }

    // We require rotation and tilt to perform the conversion to X and Y tilt angles
    if (pen.tilt != LI_TILT_UNKNOWN && pen.rotation != LI_ROT_UNKNOWN) {
      auto rotationRads = pen.rotation * (M_PI / 180.f);
      auto tiltRads = pen.tilt * (M_PI / 180.f);
      auto r = std::sin(tiltRads);
      auto z = std::cos(tiltRads);

      // Convert polar coordinates into X and Y tilt angles
      penInfo.penMask |= PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
      penInfo.tiltX = (INT32) (std::atan2(std::sin(-rotationRads) * r, z) * 180.f / M_PI);
      penInfo.tiltY = (INT32) (std::atan2(std::cos(-rotationRads) * r, z) * 180.f / M_PI);
    } else {
      penInfo.tiltX = 0;
      penInfo.tiltY = 0;
    }

    if (!inject_synthetic_pointer_input(raw->global, raw->pen, &raw->penInfo, 1)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to inject virtual pen input: "sv << err;
      return;
    }

    // Clear pointer flags that should only remain set for one frame
    penInfo.pointerInfo.pointerFlags &= ~EDGE_TRIGGERED_POINTER_FLAGS;

    // If we still have an active pen interaction, refresh the pen state periodically
    if (penInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
      raw->penRepeatTask = task_pool.pushDelayed(repeat_pen, ISPI_REPEAT_INTERVAL, raw).task_id;
    }
  }

  void unicode(input_t &input, const char *utf8, int size) {
    // We can do no worse than one UTF-16 character per byte of UTF-8
    WCHAR wide[size];

    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, size, wide, size);
    if (chars <= 0) {
      return;
    }

    // Send all key down events
    for (int i = 0; i < chars; i++) {
      INPUT input {};
      input.type = INPUT_KEYBOARD;
      input.ki.wScan = wide[i];
      input.ki.dwFlags = KEYEVENTF_UNICODE;
      send_input(input);
    }

    // Send all key up events
    for (int i = 0; i < chars; i++) {
      INPUT input {};
      input.type = INPUT_KEYBOARD;
      input.ki.wScan = wide[i];
      input.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
      send_input(input);
    }
  }

  /**
   * @brief Allocates a new virtual gamepad.
   * @param input The raw input structure.
   * @param id The virtual gamepad index.
   * @param metadata The virtual gamepad metadata.
   * @param feedback_queue The feedback queue used to transmit virtual gamepad output data.
   */
  /**
   * @brief The virtual gamepad profiles a Duo session can present, and the controller shape each one
   *        drives.
   *
   * These are the profile names upstream used for the Virtual HID Broker backend, minus the ones a Duo
   * session cannot create. `xone` and `xseries` are absent because the bridge refuses every Xbox One and
   * Xbox Series profile in the HIDMaestro catalog: each one's product id is claimed by the in-box
   * xinputhid.inf, which is recorded in the bridge's own load report (xbox-one-original.json 02D1,
   * xbox-one-s.json 02EA, xbox-series-xs-bt.json 0B13 and four more, out of 329 profiles read), so those
   * pads reach a Duo session as their Xbox 360 USB identity through the XUSB companion. Offering them
   * selected a controller shape that was never created and left the web UI promising a device a session
   * could not make. `switch` and `generic` are absent because the HIDMaestro profiles for those devices
   * use report layouts this file does not produce.
   */
  constexpr std::array<std::pair<std::string_view, DUO_CONTROLLER_TYPE>, 4> duo_gamepad_profiles {{
    std::pair {"x360"sv, DuoControllerTypeXbox},
    std::pair {"ds4"sv, DuoControllerTypeDualShock4},
    std::pair {"ds5"sv, DuoControllerTypeDualSense},
    std::pair {"ds5e"sv, DuoControllerTypeDualSenseEdge},
  }};

  int alloc_gamepad(input_t &input, const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue) {
    // Cast the raw input structure
    auto raw = (input_raw_t *) input.get();

    // The selected gamepad type
    DUO_CONTROLLER_TYPE selectedGamepadType = DuoControllerTypeXbox;

    if (const auto profile = std::ranges::find(duo_gamepad_profiles, config::input.gamepad, &std::pair<std::string_view, DUO_CONTROLLER_TYPE>::first); profile != duo_gamepad_profiles.end()) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be a " << profile->first << " controller (manual selection)"sv;
      selectedGamepadType = profile->second;
    } else if (metadata.type == LI_CTYPE_PS) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be a DualShock 4 controller (auto-selected by client-reported type)"sv;
      selectedGamepadType = DuoControllerTypeDualShock4;
    } else if (config::input.motion_as_ds4 && (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be a DualShock 4 controller (auto-selected by motion sensor presence)"sv;
      selectedGamepadType = DuoControllerTypeDualShock4;
    } else if (config::input.touchpad_as_ds4 && (metadata.capabilities & LI_CCAP_TOUCHPAD)) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be a DualShock 4 controller (auto-selected by touchpad presence)"sv;
      selectedGamepadType = DuoControllerTypeDualShock4;
    } else {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be a Xbox 360 controller (default)"sv;
    }

    if (selectedGamepadType == DuoControllerTypeXbox) {
      if (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO)) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has motion sensors, but they are not usable when emulating an Xbox 360 controller"sv;
      }
      if (metadata.capabilities & LI_CCAP_TOUCHPAD) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has a touchpad, but it is not usable when emulating an Xbox 360 controller"sv;
      }
      if (metadata.capabilities & LI_CCAP_RGB_LED) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has an RGB LED, but it is not usable when emulating an Xbox 360 controller"sv;
      }
    } else if (selectedGamepadType != DuoControllerTypeXbox) {
      if (!(metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " is emulating a PlayStation controller, but the client gamepad doesn't have motion sensors active"sv;
      }
      if (!(metadata.capabilities & LI_CCAP_TOUCHPAD)) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " is emulating a PlayStation controller, but the client gamepad doesn't have a touchpad"sv;
      }
    }

    // Allocate a new virtual gamepad
    return raw->duo->alloc_gamepad_internal(id, feedback_queue, selectedGamepadType);
  }

  /**
   * @brief Re-points a retained virtual gamepad at the feedback queue of the client that reconnected.
   * @param input The raw input structure.
   * @param id The virtual gamepad index.
   * @param feedback_queue The feedback queue used to transmit virtual gamepad output data.
   * @returns 0 if the gamepad was rebound.
   */
  int rebind_gamepad(input_t &input, const gamepad_id_t &id, feedback_queue_t feedback_queue) {
    // Cast the raw input structure
    auto raw = (input_raw_t *) input.get();

    // Rebind the virtual gamepad
    return raw->duo->rebind_gamepad(id.globalIndex, feedback_queue);
  }

  /**
   * @brief Frees the given virtual gamepad.
   * @param input The raw input structure.
   * @param nr The virtual gamepad index.
   */
  void free_gamepad(input_t &input, int nr) {
    // Cast the raw input structure
    auto raw = (input_raw_t *) input.get();

    // Free the virtual gamepad
    raw->duo->free_target(nr);
  }

  /**
   * @brief Snaps to the analog stick axis boundary.
   * @param val The analog stick axis.
   * @return The snapped analog stick axis.
   */
  static inline uint16_t snap_to_analog_stick_axis_boundary(int16_t val) {
    // Convert signed range (-32768..32767) to unsigned (0..65535)
    const uint16_t unsigned_val = static_cast<uint16_t>(static_cast<int32_t>(val) + 32768);

    // Distance to the lower bound (0)
    const uint16_t dist_low = unsigned_val;

    // Distance to the upper bound (65535)
    const uint16_t dist_high = 65535 - unsigned_val;

    // We're close enough to the lower boundary
    if (dist_low <= 10) {
      return 0;
    }

    // We're close enough to the upper boundary
    if (dist_high <= 10) {
      return 65535;
    }

    // Keep the original value
    return unsigned_val;
  }

  /**
   * @brief Converts the client's d-pad flags into a HIDMaestro hat position.
   * @param flags The client button mask.
   * @return 0 when nothing is held, otherwise the octant clockwise from north: 1 = up, 3 = right,
   *         5 = down, 7 = left, with the diagonals on the even values.
   */
  static uint32_t duo_hat(std::uint32_t flags) {
    const bool up = (flags & DPAD_UP) != 0;
    const bool down = (flags & DPAD_DOWN) != 0;
    const bool left = (flags & DPAD_LEFT) != 0;
    const bool right = (flags & DPAD_RIGHT) != 0;

    if (up && right) {
      return 2;  // Northeast
    }
    if (right && down) {
      return 4;  // Southeast
    }
    if (down && left) {
      return 6;  // Southwest
    }
    if (left && up) {
      return 8;  // Northwest
    }
    if (up) {
      return 1;  // North
    }
    if (right) {
      return 3;  // East
    }
    if (down) {
      return 5;  // South
    }
    if (left) {
      return 7;  // West
    }
    return 0;  // Neutral
  }

  /**
   * @brief Fills a controller's semantic frame from the state the client sent.
   *
   * This is the whole of Duo's gamepad encoding on this side. Which descriptor field each value ends up
   * in is decided by the controller's own HIDMaestro profile, because the profiles do not agree: Xbox
   * 360 carries its triggers as a combined Z plus a separate Vx/Vy pair, Xbox One and Series put them on
   * Z/Rz as 10-bit fields, and the Sony profiles put the right stick on Z/Rz and the triggers on Rx/Ry.
   * Deciding it here instead is what previously fed one fixed layout to every profile.
   *
   * @param gamepad The gamepad to update.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   */
  static void duo_update_state(gamepad_context_t &gamepad, const gamepad_state_t &gamepad_state) {
    auto &state = gamepad.state;
    const auto flags = gamepad_state.buttonFlags;

    // Sticks. The client reports a signed axis with up positive; HID sticks are down-positive, so the
    // vertical axes are flipped here rather than per profile.
    state.leftStickX = snap_to_analog_stick_axis_boundary(gamepad_state.lsX) / 65535.0f;
    state.leftStickY = (65535 - snap_to_analog_stick_axis_boundary(gamepad_state.lsY)) / 65535.0f;
    state.rightStickX = snap_to_analog_stick_axis_boundary(gamepad_state.rsX) / 65535.0f;
    state.rightStickY = (65535 - snap_to_analog_stick_axis_boundary(gamepad_state.rsY)) / 65535.0f;

    // Triggers arrive as 0..255 and are normalized here; the profile scales them into whatever width it
    // declares, which is 10 bits on the Xbox One family and 8 on the Sony pads.
    state.leftTrigger = gamepad_state.lt / 255.0f;
    state.rightTrigger = gamepad_state.rt / 255.0f;

    state.hat = duo_hat(flags);

    // Buttons. HOME is the console's own button, so it is Guide for every family: the Xbox profiles
    // route it to the descriptor's System Main Menu bit or to the GIP payload, and the Sony profiles
    // route it to PS through their buttonMap. MISC_BUTTON is the DualSense mic mute, which HIDMaestro
    // models as the vendor-extra Misc1 slot rather than as Guide, so it no longer doubles up.
    std::uint32_t buttons = 0;
    if ((flags & A) != 0) {
      buttons |= DUO_HID_BUTTON_A;
    }
    if ((flags & B) != 0) {
      buttons |= DUO_HID_BUTTON_B;
    }
    if ((flags & X) != 0) {
      buttons |= DUO_HID_BUTTON_X;
    }
    if ((flags & Y) != 0) {
      buttons |= DUO_HID_BUTTON_Y;
    }
    if ((flags & LEFT_BUTTON) != 0) {
      buttons |= DUO_HID_BUTTON_LEFT_BUMPER;
    }
    if ((flags & RIGHT_BUTTON) != 0) {
      buttons |= DUO_HID_BUTTON_RIGHT_BUMPER;
    }
    if ((flags & BACK) != 0) {
      buttons |= DUO_HID_BUTTON_BACK;
    }
    if ((flags & START) != 0) {
      buttons |= DUO_HID_BUTTON_START;
    }
    if ((flags & LEFT_STICK) != 0) {
      buttons |= DUO_HID_BUTTON_LEFT_STICK;
    }
    if ((flags & RIGHT_STICK) != 0) {
      buttons |= DUO_HID_BUTTON_RIGHT_STICK;
    }
    if ((flags & HOME) != 0) {
      buttons |= DUO_HID_BUTTON_GUIDE;
    }
    if ((flags & TOUCHPAD_BUTTON) != 0) {
      buttons |= DUO_HID_BUTTON_TOUCHPAD;
    }
    if ((flags & MISC_BUTTON) != 0) {
      buttons |= DUO_HID_BUTTON_MISC1;
    }
    // The DualSense Edge carries two paddle pairs, the rear buttons and the front Fn buttons. The
    // client numbers them; HIDMaestro names them by side and pair.
    if ((flags & PADDLE1) != 0) {
      buttons |= DUO_HID_BUTTON_LEFT_PADDLE2;
    }
    if ((flags & PADDLE2) != 0) {
      buttons |= DUO_HID_BUTTON_RIGHT_PADDLE2;
    }
    if ((flags & PADDLE3) != 0) {
      buttons |= DUO_HID_BUTTON_LEFT_PADDLE;
    }
    if ((flags & PADDLE4) != 0) {
      buttons |= DUO_HID_BUTTON_RIGHT_PADDLE;
    }

    state.buttons = buttons;
  }

  /**
   * @brief Updates virtual gamepad with the provided gamepad state.
   * @param input The input context.
   * @param nr The gamepad index to update.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   */
  void gamepad_update(input_t &input, int nr, const gamepad_state_t &gamepad_state) {
    auto duo = ((input_raw_t *) input.get())->duo;

    auto &gamepad = duo->gamepads[nr];
    if (!gamepad.gp) {
      return;
    }

    duo_update_state(gamepad, gamepad_state);
    duo->SendState(nr, gamepad.state);
  }

  /**
   * @brief Handles a gamepad touchpad event.
   *
   * The client identifies a contact by pointer id; a DualShock 4 and a DualSense identify it by which of
   * their two touch records is occupied. A contact that goes down takes the first free record and keeps
   * it until it is lifted, so two contacts in flight never trade places mid-gesture.
   *
   * The client gives coordinates as 0.0 to 1.0 across the pad; the pad describes its own surface as
   * 1920 x 943 and puts those units in its touch records, so the scaling happens here.
   *
   * A record nobody is holding is left clear, and the bridge writes a clear record as lifted. That is what
   * separates a touchpad nobody is touching from one that reads as a finger pressed at its top-left corner.
   *
   * @param input The global input context.
   * @param touch The touch event.
   */
  void gamepad_touch(input_t &input, const gamepad_touch_t &touch) {
    auto duo = ((input_raw_t *) input.get())->duo;

    auto &gamepad = duo->gamepads[touch.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    // Touch is only reported by the controllers that have a touchpad.
    if (gamepad.type == DuoControllerTypeXbox) {
      return;
    }

    // One touch record of the frame: whether it is occupied, and where.
    auto set_record = [&gamepad](uint8_t record, ULONG active, ULONG x, ULONG y) {
      switch (record) {
        case 0:
          gamepad.state.touchpadFinger0Active = active;
          gamepad.state.touchpadFinger0X = x;
          gamepad.state.touchpadFinger0Y = y;
          break;
        case 1:
          gamepad.state.touchpadFinger1Active = active;
          gamepad.state.touchpadFinger1X = x;
          gamepad.state.touchpadFinger1Y = y;
          break;
      }
    };

    uint8_t record = 0;
    if (touch.eventType == LI_TOUCH_EVENT_DOWN) {
      if (gamepad.available_pointers & 0x1) {
        gamepad.pointer_id_map[touch.pointerId] = record = 0;
        gamepad.available_pointers = (uint8_t) (gamepad.available_pointers & ~0x1u);
      } else if (gamepad.available_pointers & 0x2) {
        gamepad.pointer_id_map[touch.pointerId] = record = 1;
        gamepad.available_pointers = (uint8_t) (gamepad.available_pointers & ~0x2u);
      } else {
        BOOST_LOG(warning) << "No more free touchpad records! Did the client miss a touch up event?"sv;
        return;
      }
    } else if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      set_record(0, 0, 0, 0);
      set_record(1, 0, 0, 0);

      gamepad.pointer_id_map.clear();
      gamepad.available_pointers = 0x3;
    } else {
      auto mapping = gamepad.pointer_id_map.find(touch.pointerId);
      if (mapping == gamepad.pointer_id_map.end()) {
        BOOST_LOG(warning) << "Touchpad record not found! Did the client miss a touch down event?"sv;
        return;
      }

      record = mapping->second;
      if (touch.eventType == LI_TOUCH_EVENT_UP || touch.eventType == LI_TOUCH_EVENT_CANCEL) {
        gamepad.pointer_id_map.erase(mapping);
        gamepad.available_pointers = (uint8_t) (gamepad.available_pointers | (1u << record));
      } else if (touch.eventType != LI_TOUCH_EVENT_MOVE) {
        BOOST_LOG(warning) << "Unsupported touchpad event for gamepad: "sv << (uint32_t) touch.eventType;
        return;
      }
    }

    if (touch.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
      // Clamp into the pad's own touchpad space. A contact is never reported past the last coordinate the
      // pad can name, which is one short of the extent.
      auto to_pad = [](float value, float extent) -> ULONG {
        if (value <= 0.0f) {
          return 0;
        }
        if (value >= 1.0f) {
          return (ULONG) (extent - 1.0f);
        }
        return (ULONG) (value * extent);
      };

      bool lifted = touch.eventType == LI_TOUCH_EVENT_UP || touch.eventType == LI_TOUCH_EVENT_CANCEL;
      set_record(record, lifted ? 0u : 1u, to_pad(touch.x, duo_touchpad_width), to_pad(touch.y, duo_touchpad_height));
    }

    duo->SendState(touch.id.globalIndex, gamepad.state);
  }

  /**
   * @brief Handles a gamepad motion event.
   *
   * The client reports an accelerometer in m/s^2 and a gyroscope in deg/s; the pad's own report carries
   * counts, and its profile names the byte each count belongs at. Converting here is what keeps that
   * division: this file decides what a count means, DuoHid decides where it is written.
   *
   * @param input The global input context.
   * @param motion The motion event.
   */
  void gamepad_motion(input_t &input, const gamepad_motion_t &motion) {
    auto duo = ((input_raw_t *) input.get())->duo;

    auto &gamepad = duo->gamepads[motion.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    // Motion is only reported by the controllers whose profiles carry the sensors.
    if (gamepad.type == DuoControllerTypeXbox) {
      return;
    }

    switch (motion.motionType) {
      case LI_MOTION_TYPE_ACCEL:
        duo_put_motion(gamepad.state, duo_accel_counts(motion.x), duo_accel_counts(motion.y), duo_accel_counts(motion.z), &DuoHidGamepadState_t::accelX, &DuoHidGamepadState_t::accelY, &DuoHidGamepadState_t::accelZ);
        break;
      case LI_MOTION_TYPE_GYRO:
        // The client names rotation by the axis it is about, which is the same naming these pads use for
        // their gyroscope fields: x is pitch, y is yaw, z is roll.
        duo_put_motion(gamepad.state, duo_gyro_counts(motion.x), duo_gyro_counts(motion.y), duo_gyro_counts(motion.z), &DuoHidGamepadState_t::gyroPitch, &DuoHidGamepadState_t::gyroYaw, &DuoHidGamepadState_t::gyroRoll);
        break;
      default:
        BOOST_LOG(warning) << "Unknown gamepad motion sensor type: "sv << (uint32_t) motion.motionType;
        return;
    }

    duo->SendState(motion.id.globalIndex, gamepad.state);
  }

  /**
   * @brief Sends a gamepad battery event to the OS.
   *
   * The charge the player's own pad is at arrives here: the client measures it and sends a battery packet,
   * and this is where it reaches the report of the pad the game sees. It is the only route a virtual pad
   * has to a battery, because it does not have one - the byte is whatever the caller states, so stating
   * nothing is not neutral either: a Sony report at level 0 reads as a flat cell, which is a controller
   * forever on the edge of dying in whatever shows the charge. A pad whose profile declares no battery byte
   * is unaffected, because the bridge writes only what the profile declares, and a client that never sends
   * a packet leaves the resting state set where the frame is created: a full cell, on charge, powered over
   * USB.
   *
   * @param input The global input context.
   * @param battery The battery event.
   */
  void gamepad_battery(input_t &input, const gamepad_battery_t &battery) {
    auto duo = ((input_raw_t *) input.get())->duo;

    auto &gamepad = duo->gamepads[battery.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    const duo_battery_fields_t carried {gamepad.state.batteryLevel, gamepad.state.batteryCharging, gamepad.state.batteryFull};
    const auto charge = duo_battery_from_packet(battery.state, battery.percentage, carried);

    gamepad.state.batteryLevel = charge.level;
    gamepad.state.batteryCharging = charge.charging;
    gamepad.state.batteryFull = charge.full;

    duo->SendState(battery.id.globalIndex, gamepad.state);
  }

  void freeInput(input_raw_t *input) {
    std::default_delete<input_raw_t> {}(input);
  }

  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input) {
    static std::vector<supported_gamepad_t> gamepads;
    gamepads.clear();

    if (config::input.gamepad_driver == config::GAMEPAD_DRIVER_NONE) {
      return gamepads;
    }

    // A virtual gamepad needs DuoHid.dll to have loaded and initialized for this session.
    const auto available = input != nullptr && ((input_raw_t *) input->get())->duo != nullptr;
    const auto reason = available ? "" : "gamepads.hidmaestro-not-available";

    gamepads.emplace_back(std::string {"auto"}, available, reason);
    for (const auto &[name, type] : duo_gamepad_profiles) {
      gamepads.emplace_back(std::string {name}, available, reason);
    }

    return gamepads;
  }

  /**
   * @brief Returns the supported platform capabilities to advertise to the client.
   * @return Capability flags.
   */
  platform_caps::caps_t get_capabilities() {
    platform_caps::caps_t caps = 0;

    // A touchpad and motion sensors reach the host through the profiles that have them. Xbox-shaped
    // profiles - the one Xbox entry Duo has, which is the 360 - report neither, so advertising them for
    // that selection would promise a client a touchpad and IMU its session will never show.
    if (config::input.gamepad != "x360"sv) {
      caps |= platform_caps::controller_touch;
    }

    // We support pen and touch input on Win10 1809+
    if (GetProcAddress(GetModuleHandleA("user32.dll"), "CreateSyntheticPointerDevice") != nullptr) {
      if (config::input.native_pen_touch) {
        caps |= platform_caps::pen_touch;
      }
    } else {
      BOOST_LOG(warning) << "Touch input requires Windows 10 1809 or later"sv;
    }

    return caps;
  }
}  // namespace platf
