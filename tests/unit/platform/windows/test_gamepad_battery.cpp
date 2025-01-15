/**
 * @file tests/unit/platform/windows/test_gamepad_battery.cpp
 * @brief Tests for what a client's battery packet does to the charge a Duo virtual gamepad reports.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <cstdint>

  // local includes
  #include <src/platform/common.h>
  #include <src/platform/windows/duo_battery.h>

namespace {
  /**
   * @brief The states a client can state about a cell, as moonlight-common-c's Limelight.h numbers them.
   *
   * They are spelled out as values here so a test says what a client puts on the wire, and not what a
   * header happens to name it this revision.
   */
  constexpr std::uint8_t state_unknown = 0x00;
  constexpr std::uint8_t state_not_present = 0x01;
  constexpr std::uint8_t state_discharging = 0x02;
  constexpr std::uint8_t state_charging = 0x03;
  constexpr std::uint8_t state_not_charging = 0x04;
  constexpr std::uint8_t state_full = 0x05;
  constexpr std::uint8_t percentage_unknown = 0xFF;

  /**
   * @brief The charge a virtual gamepad is created with.
   *
   * A pad has no cell of its own, so it is stated at the top of its ramp in its charging state, until a
   * client reads the charge off the controller it is holding and replaces it. These are the values the
   * path this replaces stated (DuoController/DuoController.c: PowerPercent 10, PowerState Charging), read
   * from the same header this path uses, so the tests are reading what gets submitted rather than a
   * second copy of the choice.
   */
  constexpr auto resting = platf::duo_battery_rest_fields();

  /**
   * @brief Applies one client packet to a charge.
   */
  platf::duo_battery_fields_t state_of(std::uint8_t state, std::uint8_t percentage, platf::duo_battery_fields_t carried = resting) {
    return platf::duo_battery_from_packet(state, percentage, carried);
  }
}  // namespace

namespace {
  /**
   * @brief A charge a client is working with must not arrive as the byte a pad's consumers read as flat.
   */
  /**
   * @brief The charge a pad is created with has to name one power state, not two bits at once.
   *
   * A DualSense battery byte carries its level and, above it, a power state. DuoController/DUOCONTROLLER.H
   * declares that byte as PowerPercent : 4 under PowerState : 4 and names the values the state takes -
   * Discharging 0x0, Charging 0x1, Complete 0x2, AbnormalVoltage 0xA, AbnormalTemperature 0xB, ChargingError
   * 0xF - with the level meaningful only in the Discharging and Charging states. A profile puts the pad's
   * charging bit in the state's low bit and its full bit in the next one, so naming both writes 0x3, a
   * value that list has no entry for, and a consumer that cannot name the state has no percentage to show.
   * Neither the charge a pad rests in nor any charge a client can put on a frame names the two together.
   */
  TEST(DuoGamepadBattery, AChargeNamesOnePowerStateRatherThanTwoBits) {
    EXPECT_EQ(platf::duo_battery_max_level, resting.level);
    EXPECT_EQ(1, resting.charging) << "the legacy path rested a pad in Charging, the state DuoController names 0x1";
    EXPECT_EQ(0, resting.full) << "Charging and full together write 0x3 into the state half of the byte";

    const std::uint8_t states[] = {state_unknown, state_not_present, state_discharging, state_charging, state_not_charging, state_full};
    const std::uint8_t percentages[] = {0, 4, 50, 96, 100, percentage_unknown};
    for (const std::uint8_t state : states) {
      for (const std::uint8_t percentage : percentages) {
        const auto charge = state_of(state, percentage);
        EXPECT_EQ(0, charge.charging & charge.full)
          << "state " << (int) state << " at " << (int) percentage << " percent names both bits, which is 0x3 "
                                                                      "in the state half of a DualSense byte";
      }
    }
  }

  TEST(DuoGamepadBattery, ChargeInUseIsNotReportedAsFlat) {
    const auto at_87 = state_of(state_discharging, 87);
    EXPECT_EQ(9, at_87.level) << "a cell at 87 percent is nine tenths of these pads' ramp";
    EXPECT_EQ(0, at_87.charging);
    EXPECT_EQ(0, at_87.full);

    const auto at_96 = state_of(state_discharging, 96);
    EXPECT_EQ(10, at_96.level) << "a level is a tenth of a charge, rounded, so 96 is not two tenths flat";

    // The reading that started this: a pad on a low cell. The pad cannot report a fifth of a level, so
    // this is the lowest charge above "flat", and it must not land on the flat one.
    const auto at_5 = state_of(state_discharging, 5);
    EXPECT_EQ(1, at_5.level) << "a cell at 5 percent has to be reported as a charge, not as byte 0";

    // Where the rounding does land on the flat byte, stated rather than discovered: a client at 4 percent
    // is nearer to empty than to a tenth, and byte 0 is what that means on the pad.
    const auto at_4 = state_of(state_discharging, 4);
    EXPECT_EQ(0, at_4.level) << "4 percent rounds to the bottom of the ramp, which is the pad's own reading of empty";

    for (const auto percentage : {0, 1, 4, 5, 45, 50, 96, 99, 100}) {
      const auto charge = state_of(state_discharging, (std::uint8_t) percentage);
      EXPECT_LE(charge.level, 10) << percentage << " percent stays on a ramp that ends at 10";
    }
  }

  /**
   * @brief A packet that states nothing about the cell is not evidence the cell went flat.
   */
  TEST(DuoGamepadBattery, APacketThatStatesNothingKeepsTheChargeThePadCarries) {
    for (const auto state : {state_unknown, state_not_present}) {
      const auto unchanged = state_of(state, percentage_unknown);
      EXPECT_EQ(resting.level, unchanged.level);
      EXPECT_EQ(resting.charging, unchanged.charging);
      EXPECT_EQ(resting.full, unchanged.full)
        << "a client that knows nothing about its cell must not leave the pad reading as a dying controller";
    }

    // The state and the percentage are independent halves of a packet. A client that states a state but no
    // percentage changes the state bits and keeps the charge it was silent about.
    const auto state_only = state_of(state_discharging, percentage_unknown);
    EXPECT_EQ(0, state_only.charging);
    EXPECT_EQ(0, state_only.full);
    EXPECT_EQ(resting.level, state_only.level) << "a percentage this client did not measure is not a 0 percent reading";

    // A percentage outside the range a client may state is not a measurement either.
    const auto out_of_range = state_of(state_discharging, 0xFE, {2, 0, 0});
    EXPECT_EQ(2, out_of_range.level) << "254 is not a tenth of anything, and is not the sentinel either, so it is refused";
  }

  /**
   * @brief The charging and full bits say what the client said, and nothing else.
   */
  TEST(DuoGamepadBattery, TheChargingAndFullBitsFollowWhatTheClientStates) {
    const auto on_cable_taking_a_charge = state_of(state_charging, 50);
    EXPECT_EQ(5, on_cable_taking_a_charge.level);
    EXPECT_EQ(1, on_cable_taking_a_charge.charging);
    EXPECT_EQ(0, on_cable_taking_a_charge.full) << "a cell taking a charge is not a full one";

    const auto reported_full = state_of(state_full, 100);
    EXPECT_EQ(10, reported_full.level);
    EXPECT_EQ(0, reported_full.charging) << "a cell reported full is not taking a charge";
    EXPECT_EQ(1, reported_full.full);

    const auto cable_at_full = state_of(state_not_charging, 100);
    EXPECT_EQ(1, cable_at_full.full) << "a cable that is not taking a charge at a full cell is still a full cell";

    const auto cable_below_full = state_of(state_not_charging, 60);
    EXPECT_EQ(6, cable_below_full.level);
    EXPECT_EQ(0, cable_below_full.charging);
    EXPECT_EQ(0, cable_below_full.full) << "a cable alone is not a charge, and is not a full cell";

    // The reading a DualSense gives at 100 percent on its own cell: full charge, no cable. The full bit
    // belongs to the client's state and not to the percentage, because these pads pack both in one byte.
    const auto full_but_discharging = state_of(state_discharging, 100);
    EXPECT_EQ(10, full_but_discharging.level);
    EXPECT_EQ(0, full_but_discharging.full) << "100 percent in use is a full charge, not a cell that is done";
  }

  /**
   * @brief A packet replaces what the pad was created with, in both directions.
   */
  TEST(DuoGamepadBattery, AClientReadingItsOwnCellReplacesTheRestingCharge) {
    // From the pad's own 5 percent, which is the reading a shell or launcher would otherwise have shown as
    // a controller about to die.
    const auto stated_low = state_of(state_discharging, 5, resting);
    EXPECT_EQ(1, stated_low.level);
    EXPECT_EQ(0, stated_low.charging);
    EXPECT_EQ(0, stated_low.full);

    // And back up again: the resting charge is not sticky once a client has stated a real one.
    const auto stated_high = state_of(state_discharging, 92, {1, 0, 0});
    EXPECT_EQ(9, stated_high.level);
    EXPECT_EQ(0, stated_high.full);
  }
}  // namespace
#endif
