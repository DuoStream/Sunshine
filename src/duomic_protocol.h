/**
 * @file src/duomic_protocol.h
 * @brief What a client's microphone frame looks like on the control stream, and what has to be true before
 *        either side is allowed to put one on the wire or read one off it.
 *
 * A microphone frame is not a GameStream message. It is one 20 ms slice of mono Opus carrying the voice of
 * whoever is speaking into the client, placed inside the control tunnel the session already paired,
 * authenticated and encrypted, in the shape the moonlight-mic wire format states: eight big-endian header
 * bytes and the encoded bytes after them. Nothing here goes near the voice itself beyond pointing at the
 * bytes, so it can be read and tested without a decoder, a client, or a session.
 */

#ifndef SRC_DUOMIC_PROTOCOL_H_
#define SRC_DUOMIC_PROTOCOL_H_

// standard includes
#include <cstddef>
#include <cstdint>
#include <span>

namespace duomic {
  /**
   * @brief The control-stream message type a microphone frame arrives as.
   *
   * Sunshine's extension messages live in the 0x55xx range: 0x5500 rumble triggers, 0x5501 motion event,
   * 0x5502 RGB LED and the frame FEC status, 0x5503 adaptive triggers. The client's microphone takes 0x5510,
   * which leaves the 0x5504 to 0x550F gap for whatever upstream claims next. A stock client never sends this
   * type, and a host that does not know it drops it the way it drops any unmapped type.
   */
  inline constexpr std::uint16_t packet_type = 0x5510;

  /**
   * @brief The bit this host sets in `x-ss-general.featureFlags` to say it can take a client's microphone.
   *
   * The bit is only offered when there is somewhere to put the voice, which today means a live Duo
   * microphone bridge in this Windows session. A client that was not patched for the feature ignores it,
   * and a patched client that sees it clear never sends a frame, so an unprepared host is never handed
   * audio it has nowhere to take.
   */
  inline constexpr std::uint32_t host_feature = 0x100;

  /**
   * @brief The bit a client sets in `x-ml-general.featureFlags` to say it can send its microphone.
   *
   * A patched client sets it whether or not its user has the microphone switched on, because the bit states
   * a capability rather than a choice. The choice shows up as frames arriving, or not.
   */
  inline constexpr std::uint32_t client_feature = 0x04;

  /**
   * @brief Samples in one frame, fixed by the wire format rather than by anything a client states.
   *
   * 20 ms at the 48 kHz the session's audio already runs at. The decoder is always asked for this many
   * samples and never for a number read off the wire, so a stated length cannot make it write past the
   * buffer it was given.
   */
  inline constexpr int frame_samples = 960;

  /**
   * @brief The largest Opus payload a frame may carry.
   *
   * A 20 ms mono frame at the format's 24 kbps target is around 60 bytes. 1500 is the client's own send
   * limit, so a payload above it is either malformed or somebody's invention, and is refused before it
   * reaches a decoder.
   */
  inline constexpr std::size_t max_opus_bytes = 1500;

  /**
   * @brief The size of the frame header, before the encoded bytes.
   */
  inline constexpr std::size_t header_bytes = 8;

  /**
   * @brief One client microphone frame, with the encoded bytes pointed at rather than copied.
   */
  struct frame_t {
    std::uint16_t sequence;  ///< Increments by one per frame and wraps at 65535; the host uses it to drop repeats and late arrivals.
    std::uint32_t timestamp;  ///< Samples since the first frame of the session, which the bridge does not need because the session paces on its own clock.
    std::span<const unsigned char> opus;  ///< The encoded frame.
  };

  /**
   * @brief Split a control-stream payload into a microphone frame, copying and decoding nothing.
   *
   * @param bytes The payload that arrived, with the message type already taken off.
   * @param frame Set to the frame's fields when, and only when, the call returns `true`.
   * @return `true` when the payload is a whole frame whose stated payload length matches the bytes that arrived.
   */
  inline bool parse(std::span<const unsigned char> bytes, frame_t &frame) noexcept {
    if (bytes.size() < header_bytes + 1 || bytes.size() > header_bytes + max_opus_bytes) {
      return false;
    }

    const auto opus_bytes = (std::uint16_t(bytes[2]) << 8) | bytes[3];
    if (opus_bytes == 0 || std::size_t(opus_bytes) + header_bytes != bytes.size()) {
      return false;
    }

    frame.sequence = (std::uint16_t(bytes[0]) << 8) | bytes[1];
    frame.timestamp = (std::uint32_t(bytes[4]) << 24) | (std::uint32_t(bytes[5]) << 16) |
                      (std::uint32_t(bytes[6]) << 8) | bytes[7];
    frame.opus = bytes.subspan(header_bytes);

    return true;
  }

  /**
   * @brief Decide whether one frame number follows another across the 16-bit wrap.
   *
   * @param incoming The number on the frame that just arrived.
   * @param previous The number on the last frame that was accepted.
   * @return `true` when `incoming` is ahead of `previous`, so ahead that a retransmitted or reordered frame
   *         cannot be mistaken for the next one.
   */
  inline bool newer(std::uint16_t incoming, std::uint16_t previous) noexcept {
    const auto ahead = std::uint16_t(incoming - previous);

    return ahead != 0 && ahead < 0x8000;
  }

  /**
   * @brief Decide whether a client is allowed to have sent this frame to this host.
   *
   * A microphone is a person's voice, so it only travels inside the tunnel the session established: the
   * client has to have said it can send one, the control stream has to be the encrypted variant, and the
   * payload has to have come back out of that tunnel rather than straight off the wire.
   *
   * @param client_features The `x-ml-general.featureFlags` the client negotiated with.
   * @param control_protocol_type The control protocol variant the session settled on.
   * @param decrypted `true` when the payload was taken out of an encrypted control message.
   * @return `true` when the frame may be routed to the bridge.
   */
  inline bool allowed(std::uint32_t client_features, int control_protocol_type, bool decrypted) noexcept {
    return (client_features & client_feature) != 0 && control_protocol_type == 13 && decrypted;
  }
}  // namespace duomic

#endif  // SRC_DUOMIC_PROTOCOL_H_
