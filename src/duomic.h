/**
 * @file src/duomic.h
 * @brief The bridge a Moonlight client's microphone crosses to reach a Duo session.
 *
 * A Duo session has somewhere to put a microphone, and Duo owns that place: it lays out the shared bridge,
 * keeps its heartbeat current, and reads back whatever is written into it. Sunshine's part is to decode the
 * frames a client sends on the control stream and fill the bridge's slots, and to stop when the bridge stops
 * beating. This header is that part, and nothing else: the wire format a frame arrives in is in
 * `duomic_protocol.h`, and the voice that comes back the other way is in `duomic_echo.h`.
 */

#ifndef SRC_DUOMIC_H_
#define SRC_DUOMIC_H_

// standard includes
#include <memory>
#include <string>
#include <string_view>

// local includes
#include "duomic_protocol.h"

namespace duomic {
  /**
   * @brief Whether a Duo session in this Windows session is waiting for a microphone right now.
   *
   * The answer is not a configuration option. It is whether Duo laid out a bridge here and is still keeping it
   * alive, which is what a host offers its microphone to. A Sunshine running anywhere else, or running beside
   * a Duo that is not up, says no, and a client is never handed audio its host has nowhere to take.
   *
   * @return `true` when a live bridge exists.
   */
  bool available();

  /**
   * @brief One stream's end of the bridge: Opus frames in, a session's microphone out.
   *
   * A stream that never receives a microphone frame never creates a decoder or opens a bridge. The object is
   * cheap to hold and is destroyed with the stream that holds it, which is also the point at which it gives up
   * its claim on the bridge.
   */
  class microphone_t {
  public:
    /**
     * @brief Bind to the bridge Duo laid out for this Windows session.
     */
    microphone_t();

    /**
     * @brief Bind to a bridge by name instead of the one Duo lays out.
     *
     * @param mapping_name The name to open, in the form `OpenFileMapping` takes it.
     * @details Production code uses the other constructor. This one exists so that a test can hand the bridge
     *          to a mapping it laid out itself, in a namespace it can reach without a service's privileges.
     */
    explicit microphone_t(std::string mapping_name);

    ~microphone_t();

    microphone_t(const microphone_t &) = delete;
    microphone_t &operator=(const microphone_t &) = delete;

    /**
     * @brief Take one microphone frame off the control stream and put the voice in it where the session can hear it.
     *
     * @param packet The payload of a control-stream message of type `duomic::packet_type`, with the type taken
     *        off. Anything else is refused, and nothing about a refused payload is written to the log.
     */
    void submit(std::string_view packet);

  private:
    struct impl_t;  ///< The bridge's own state, kept out of this header so that the bridge's platform details stay inside it.
    std::unique_ptr<impl_t> state;  ///< This bridge's state, made with the bridge and destroyed with it.
  };
}  // namespace duomic

#endif  // SRC_DUOMIC_H_
