/**
 * @file src/duomic_echo.h
 * @brief Taking the client's own voice back out of the audio that is on its way to the client.
 *
 * Duo plays the microphone it receives into the session, and Sunshine captures the session's speaker to send
 * the client its host audio, so an open microphone comes back to the person who was speaking - out of their
 * own speaker, a fraction of a second behind themselves. Everything Sunshine wrote into the bridge is kept as
 * a reference, and the captured buffer is searched for that same voice at whatever delay the session happens
 * to put on it and has it subtracted.
 *
 * This is not a general acoustic canceller and does not pretend to be one. It cancels the single voice this
 * process handed to the session, which it can do exactly because it holds that voice itself and never has to
 * guess what is coming back.
 */

#ifndef SRC_DUOMIC_ECHO_H_
#define SRC_DUOMIC_ECHO_H_

// standard includes
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace duomic {
  /**
   * @brief How long a recorded voice stays worth searching for after its last frame went over.
   *
   * A client whose microphone goes quiet stops sending frames, and with it stops putting its voice into the
   * session, so there is nothing left to take out of the captured audio. Holding the reference past that
   * point would only spend the search's time on a voice that is not there, and could subtract a stale
   * alignment of it.
   */
  inline constexpr std::chrono::milliseconds default_live_window {1000};

  /**
   * @brief The voice this process handed to the session, and the subtraction that undoes what came back.
   *
   * One instance is shared by the whole process, because the thread that reads a client's frames and the
   * thread that captures the session's speaker do not otherwise reach each other: the capture path sits in
   * platform code with no session to look through. `record()` and `cancel()` are each safe on their own, so
   * a second stream in the same process can capture at the same time as the first.
   */
  class echo_reference_t {
  public:
    /**
     * @brief Prepare a reference that forgets a voice once it has been quiet long enough.
     *
     * @param live_window How long the most recent frame keeps the reference worth searching. Production code
     *        leaves this at the default; a test shortens it so it does not have to wait a second.
     */
    explicit echo_reference_t(std::chrono::milliseconds live_window = default_live_window);

    /**
     * @brief Add the samples this process is about to hand to the session, so they can be found again.
     *
     * @param pcm Mono samples at the session's 48 kHz, as the decoder produced them.
     * @param count Number of samples at `pcm`.
     */
    void record(const std::int16_t *pcm, int count);

    /**
     * @brief Take the recorded voice out of a captured buffer, in place.
     *
     * The buffer is searched over its newest window of samples to find the delay the session put on the
     * voice, and the subtraction is then applied across the whole buffer at that delay. A buffer that does
     * not hold the recorded voice at all is left exactly as it arrived.
     *
     * @param interleaved Captured samples, interleaved by channel, modified in place.
     * @param frames Number of per-channel frames at `interleaved`.
     * @param channels Channels per frame.
     */
    void cancel(float *interleaved, int frames, int channels) const;

  private:
    /**
     * @brief A candidate delay, and how much of the captured window it accounts for.
     */
    struct match_t {
      double correlation {};  ///< How well this delay lines the reference up with what was captured, from -1 to 1.
      double gain {};  ///< What the reference has to be multiplied by to be the voice inside the capture.
      std::size_t lag {};  ///< How far back from the end of the capture the reference has to be read.
    };

    /**
     * @brief Measure one candidate delay against the captured window.
     *
     * @param match The best candidate so far, replaced when this one lines up better.
     * @param lag The delay to measure.
     * @param snapshot The reference tail, oldest sample first.
     * @param captured The captured window, down-mixed to mono.
     * @param captured_energy The energy of `captured`, shared by every candidate.
     */
    void measure(match_t &match, std::size_t lag, const std::vector<float> &snapshot, const std::vector<float> &captured, double captured_energy) const;

    /**
     * @brief Decide whether a candidate is close enough, and scaled plausibly enough, to subtract.
     *
     * @param match The candidate to judge.
     * @return `true` when the voice it found is the voice this process sent.
     */
    static bool plausible(const match_t &match) noexcept;

    /**
     * @brief Whether the reference still holds a voice that could be coming back right now.
     *
     * @return `true` when a frame went over recently enough to still be worth cancelling.
     */
    bool live() const;

    mutable std::mutex reference_lock;  ///< Held while the ring below is read or written; the capture thread reads, the stream thread writes.
    std::vector<float> reference;  ///< One second of the voice this process sent, as a ring of floats.
    std::size_t write_pos {};  ///< Where the next recorded sample goes, which is one past the newest sample.
    std::size_t held {};  ///< How much of the ring currently holds recorded samples.
    std::chrono::steady_clock::time_point last_record {};  ///< When the newest recorded sample went in, or nothing for a reference that never recorded.
    std::chrono::milliseconds live_window;  ///< How long `last_record` keeps this reference worth searching.
  };

  /**
   * @brief The reference the whole process shares.
   *
   * @return The one instance the bridge records into and the capture path cancels against.
   */
  echo_reference_t &echo_reference();

  /**
   * @brief Take this process's own microphone out of a buffer of captured host audio.
   *
   * @param interleaved Captured samples, interleaved by channel, modified in place.
   * @param frames Number of per-channel frames at `interleaved`.
   * @param channels Channels per frame.
   */
  void suppress_monitor(float *interleaved, int frames, int channels);
}  // namespace duomic

#endif  // SRC_DUOMIC_ECHO_H_
