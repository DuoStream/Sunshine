/**
 * @file src/platform/windows/duo_battery.h
 * @brief The charge a Duo virtual gamepad reports, and what a client's battery packet does to it.
 *
 * A virtual gamepad has no cell. What its report says about one is only ever what somebody stated, so
 * the mapping from a client's packet to the pad's own battery fields is the whole of the feature, and it
 * is kept here, away from the stream plumbing that feeds it, so it can be read and tested on its own.
 */

#ifndef SRC_PLATFORM_WINDOWS_DUO_BATTERY_H_
#define SRC_PLATFORM_WINDOWS_DUO_BATTERY_H_

#include <cstdint>

// The state and percentage values a client battery packet carries are defined here.
#include <moonlight-common-c/src/Limelight.h>

namespace platf {
  /**
   * @brief The charge a virtual gamepad's report carries, in the pad's own terms.
   *
   * These are the fields a caller submits with each frame. `level` is the charge on the ramp these pads
   * use - 0 to 10 on a DualShock 4 or DualSense - and the controller's profile renders it into the byte
   * that pad's report carries. Byte 0 of an unwritten battery byte is level 0, which a Sony pad's consumers
   * read as a cell that is nearly flat, so a pad with no cell of its own has to be given a charge when it
   * is created rather than left at whatever the memory happened to hold.
   */
  struct duo_battery_fields_t {
    std::uint8_t level;  ///< Charge on the 0..10 ramp this family's pads use.
    std::uint8_t charging;  ///< The pad's charging bit, 0 or 1.
    std::uint8_t full;  ///< The pad's full-charge bit, 0 or 1.
  };

  /**
   * @brief The top of the charge ramp the PlayStation pads report.
   *
   * A DualShock 4 and a DualSense state their charge as a level from 0 to 10 rather than a percentage, and
   * the profile turns that level into whatever byte the pad's report carries - 11 for a full cell on a
   * DualShock 4, the level itself on a DualSense. A percentage from the client is mapped onto this ramp,
   * and a virtual pad with no cell to report is stated at the top of it.
   */
  constexpr std::uint8_t duo_battery_max_level = 10;

  /**
   * @brief The charge a virtual gamepad is created with, before any client has read a cell off anything.
   *
   * These are the values the path this replaces stated. DuoController/DuoController.c gave its pad
   * `PowerPercent = 10` with `PowerState = Charging` and `PluggedUsbData = 1`, and did not also name the
   * cell complete. Leaving the full bit clear is not a style choice: DuoController/DUOCONTROLLER.H declares
   * that byte as `PowerPercent : 4` under `PowerState : 4`, and names the values the state takes as
   * Discharging 0x0, Charging 0x1, Complete 0x2, AbnormalVoltage 0xA, AbnormalTemperature 0xB and
   * ChargingError 0xF, with the level meaningful only in the Discharging and Charging states. A profile
   * packs the charging bit into the state's low bit and the full bit into the next one, so naming both
   * writes 0x3 - a value that list has no entry for - and a consumer that cannot name the state has no
   * percentage to show, which is what a charge reported as 0% looks like from outside the pad.
   *
   * @return The charge to state in the frame a virtual gamepad is created with.
   */
  constexpr duo_battery_fields_t duo_battery_rest_fields() {
    return duo_battery_fields_t {duo_battery_max_level, 1, 0};
  }

  /**
   * @brief Apply one client battery packet to the charge a frame already carries.
   *
   * The client measures the cell in the controller it is holding and states a state and a percentage, each
   * of which has a value meaning "I do not know". A packet that states nothing is not evidence the cell
   * went flat, so the corresponding field keeps the value it had.
   *
   * The states are the client's, from moonlight-common-c's Limelight.h. What the pad's report can say is
   * what its profile names: a charge on the pad's own 0..10 ramp, and the charging and full bits packed in
   * the same byte. There is no bit for "on cable but not taking a charge", because HIDMaestro's codec
   * derives the cable bit from the charging bit - so a pad held on its cable at full charge is reported as
   * full, and one on a cable that is not charging it is reported by its charge alone.
   *
   * @param state An `LI_BATTERY_STATE_*` value from the client's packet.
   * @param percentage An `LI_BATTERY_PERCENTAGE_*` value from the client's packet.
   * @param carried The charge the frame carries before this packet, returned unchanged by a packet that
   * states nothing about that part of it.
   * @return The charge to submit for the next frame.
   */
  inline duo_battery_fields_t duo_battery_from_packet(std::uint8_t state, std::uint8_t percentage, duo_battery_fields_t carried) {
    switch (state) {
      case LI_BATTERY_STATE_DISCHARGING:
        carried.charging = 0;
        carried.full = 0;
        break;
      case LI_BATTERY_STATE_CHARGING:
        carried.charging = 1;
        carried.full = 0;
        break;
      case LI_BATTERY_STATE_FULL:
        carried.charging = 0;
        carried.full = 1;
        break;
      case LI_BATTERY_STATE_NOT_CHARGING:
        // A cable that is not taking a charge says nothing about the cell beyond its charge, and a cable at
        // an unknown charge states a cell that is not going anywhere, which is what full means for a pad
        // that has no cell of its own.
        carried.charging = 0;
        carried.full = percentage >= 100;
        break;
      case LI_BATTERY_STATE_NOT_PRESENT:
      case LI_BATTERY_STATE_UNKNOWN:
      default:
        // A packet that says nothing about the cell is not evidence the cell went flat, so the charge this
        // frame already carries stands.
        break;
    }

    if (percentage != LI_BATTERY_PERCENTAGE_UNKNOWN && percentage <= 100) {
      // A level is a tenth of a charge on these pads, rounded rather than truncated so a pad at 96% is not
      // reported as two-tenths flat.
      carried.level = (std::uint8_t) ((percentage + 5) / 10);
    }

    return carried;
  }
}  // namespace platf

#endif  // SRC_PLATFORM_WINDOWS_DUO_BATTERY_H_
