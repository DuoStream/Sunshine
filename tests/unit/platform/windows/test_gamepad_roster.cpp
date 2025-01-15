/**
 * @file tests/unit/platform/windows/test_gamepad_roster.cpp
 * @brief Tests for the virtual gamepads a Duo session offers and advertises.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <array>
  #include <string_view>

  // local includes
  #include <src/config.h>
  #include <src/platform/common.h>

namespace {
  /**
   * @brief Reads the roster after putting configuration into a known state.
   *
   * @param gamepad The value of input/gamepad to test with.
   * @return The roster as Windows reports it.
   */
  const std::vector<platf::supported_gamepad_t> &roster_for(std::string_view gamepad) {
    config::input.gamepad = gamepad;
    config::input.gamepad_driver = config::GAMEPAD_DRIVER_HIDMAESTRO;
    return platf::supported_gamepads(nullptr);
  }

  /**
   * @brief Looks for one name in a roster.
   *
   * @param roster The roster to search.
   * @param name The profile name to look for.
   * @return true if the roster names that profile.
   */
  bool offers(const std::vector<platf::supported_gamepad_t> &roster, std::string_view name) {
    return std::any_of(roster.begin(), roster.end(), [&](const auto &entry) {
      return entry.name == name;
    });
  }

  struct RestoreConfig {
    std::string gamepad;
    std::string gamepad_driver;
    bool native_pen_touch;

    RestoreConfig():
        gamepad {config::input.gamepad},
        gamepad_driver {config::input.gamepad_driver},
        native_pen_touch {config::input.native_pen_touch} {
    }

    ~RestoreConfig() {
      config::input.gamepad = gamepad;
      config::input.gamepad_driver = gamepad_driver;
      config::input.native_pen_touch = native_pen_touch;
    }
  };
}  // namespace

TEST(WindowsGamepadRosterTest, OffersEveryControllerDuoCanCreate) {
  RestoreConfig restore;

  // auto is the selection that leaves the choice to the client's reported pad, and the named entries are
  // the profiles HIDMaestro has a controller for.
  const std::array<std::string_view, 5> expected {"auto", "x360", "ds4", "ds5", "ds5e"};
  const auto &roster = roster_for("auto");

  for (const auto name : expected) {
    EXPECT_TRUE(offers(roster, name)) << name << " should be a selectable controller";
  }
}

TEST(WindowsGamepadRosterTest, DoesNotOfferControllersDuoHasNoProfileFor) {
  RestoreConfig restore;

  // HIDMaestro carries no Xbox One or Xbox Series profile: those pads reach a Duo session as their Xbox
  // 360 USB identity. Offering them selected a controller shape no session could ever create.
  const std::array<std::string_view, 4> absent {"xone", "xseries", "switch", "generic"};
  const auto &roster = roster_for("auto");

  for (const auto name : absent) {
    EXPECT_FALSE(offers(roster, name)) << name << " has no profile Duo can create a controller from";
  }
}

TEST(WindowsGamepadRosterTest, ReportsNoControllerWhenTheDriverIsTurnedOff) {
  RestoreConfig restore;

  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_NONE;
  EXPECT_TRUE(platf::supported_gamepads(nullptr).empty());
}

TEST(WindowsGamepadCapabilityTest, AdvertisesTouchAndMotionForTheControllersThatReportThem) {
  RestoreConfig restore;
  config::input.native_pen_touch = false;

  // A touchpad and motion sensors are only reported by the pads whose profiles carry them, so the client
  // should be promised them for every selection except the Xbox one.
  const std::array<std::string_view, 4> reporting {"auto", "ds4", "ds5", "ds5e"};
  for (const auto name : reporting) {
    config::input.gamepad = name;
    EXPECT_NE((platf::get_capabilities() & platf::platform_caps::controller_touch), 0)
      << name << " reports a touchpad and motion sensors";
  }

  config::input.gamepad = "x360";
  EXPECT_EQ((platf::get_capabilities() & platf::platform_caps::controller_touch), 0)
    << "an Xbox-shaped profile must not promise a touchpad it cannot report";
}
#endif
