/**
 * @file src/duomic_echo.cpp
 * @brief Definitions for taking this process's own microphone out of the host audio captured for the client.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>

// local includes
#include "duomic_echo.h"

namespace duomic {
  namespace {
    /**
     * @brief How much of the sent voice is kept, in samples: one second of it.
     *
     * The delay the session puts on the voice has to fit inside this, along with the buffer being cancelled.
     */
    constexpr std::size_t reference_samples = 48000;

    /**
     * @brief How much of the captured buffer is used to find the delay, in frames: 20 ms of it.
     *
     * Long enough that a voice has structure to line up on, short enough that the search over the candidate
     * delays costs something a critical-priority audio thread can afford.
     */
    constexpr std::size_t window_samples = 960;

    /**
     * @brief The step between the delays the first pass tries, in samples: 1 ms of it.
     */
    constexpr std::size_t coarse_step = 48;

    /**
     * @brief The largest delay worth trying, in samples: half a second of it.
     *
     * Duo's bridge, the session's mixer and Sunshine's capture each add a little, and none of them add half a
     * second. Searching past this would only find coincidences.
     */
    constexpr std::size_t max_lag_samples = 24000;

    /**
     * @brief How much of a voice has to be on record before it is worth searching for, in samples: 120 ms.
     *
     * A shorter record than this is a click or a consonant, and a click lines up with almost anything.
     */
    constexpr std::size_t min_reference_samples = window_samples + 4800;

    /**
     * @brief How much energy the reference has to hold over the window before a match means anything.
     */
    constexpr double min_voice_energy = 0.2;

    /**
     * @brief How much energy the captured window has to hold before anything is taken out of it.
     *
     * A silent capture has no voice in it to remove, and dividing the match's dot product by a captured
     * energy of nothing is how a match on noise gets a gain of everything.
     */
    constexpr double min_captured_energy = 1e-6;

    /**
     * @brief How well a delay has to line the reference up with the capture before it is believed.
     */
    constexpr double min_correlation = 0.45;

    /**
     * @brief The smallest and largest scaling a believable match may have.
     *
     * The session plays the voice it was given at roughly the level it was given it, so a match that wants the
     * reference scaled by less than a twentieth or by more than four has found something else and wearing its
     * clothes.
     */
    constexpr double min_gain = 0.05;
    constexpr double max_gain = 4.0;
  }  // namespace

  echo_reference_t::echo_reference_t(std::chrono::milliseconds live_window):
      reference(reference_samples, 0.0f),
      live_window {live_window} {
  }

  void echo_reference_t::record(const std::int16_t *pcm, int count) {
    if (!pcm || count <= 0) {
      return;
    }

    std::lock_guard lock {reference_lock};
    for (int i = 0; i < count; ++i) {
      reference[write_pos] = float(pcm[i]) * (1.0f / 32768.0f);
      write_pos = (write_pos + 1) % reference_samples;
      if (held < reference_samples) {
        ++held;
      }
    }
    last_record = std::chrono::steady_clock::now();
  }

  bool echo_reference_t::live() const {
    if (last_record == std::chrono::steady_clock::time_point {}) {
      return false;
    }

    return std::chrono::steady_clock::now() - last_record <= live_window;
  }

  void echo_reference_t::measure(match_t &match, std::size_t lag, const std::vector<float> &snapshot, const std::vector<float> &captured, double captured_energy) const {
    double dot {};
    double voice_energy {};

    for (std::size_t i = 0; i < window_samples; ++i) {
      const float voice = snapshot[snapshot.size() - 1 - (lag + window_samples - 1 - i)];

      dot += captured[i] * voice;
      voice_energy += voice * voice;
    }

    if (voice_energy < min_voice_energy) {
      return;
    }

    const auto correlation = dot / std::sqrt(voice_energy * captured_energy);
    if (correlation > match.correlation) {
      match = match_t {correlation, dot / voice_energy, lag};
    }
  }

  bool echo_reference_t::plausible(const match_t &match) noexcept {
    return match.correlation >= min_correlation && match.gain >= min_gain && match.gain <= max_gain;
  }

  void echo_reference_t::cancel(float *interleaved, int frames, int channels) const {
    if (!interleaved || frames < int(window_samples) || channels < 1) {
      return;
    }

    std::size_t max_lag {};
    std::vector<float> snapshot;
    {
      std::lock_guard lock {reference_lock};

      if (!live() || held < min_reference_samples) {
        return;
      }

      max_lag = std::min(held - window_samples, max_lag_samples);

      // Every sample the search and the subtraction read lies inside this tail of the ring, so only the tail
      // is taken out from under the lock, oldest first.
      const auto span = std::min(held, max_lag + std::size_t(frames));
      snapshot.resize(span);
      if (span <= write_pos) {
        std::copy(reference.begin() + std::ptrdiff_t(write_pos - span), reference.begin() + std::ptrdiff_t(write_pos), snapshot.begin());
      } else {
        std::copy(reference.begin(), reference.begin() + std::ptrdiff_t(write_pos), snapshot.end() - std::ptrdiff_t(write_pos));
        std::copy(reference.end() - std::ptrdiff_t(span - write_pos), reference.end(), snapshot.begin());
      }
    }

    // The newest window is down-mixed to mono once, and every candidate delay is measured against that mix.
    std::vector<float> captured(window_samples);
    const auto start = std::size_t(frames) - window_samples;
    double captured_energy {};
    for (std::size_t i = 0; i < window_samples; ++i) {
      float mono {};
      for (int channel = 0; channel < channels; ++channel) {
        mono += interleaved[(start + i) * std::size_t(channels) + std::size_t(channel)];
      }
      mono /= float(channels);

      captured[i] = mono;
      captured_energy += mono * mono;
    }

    if (captured_energy < min_captured_energy) {
      return;
    }

    match_t best;
    for (std::size_t lag = 0; lag <= max_lag; lag += coarse_step) {
      measure(best, lag, snapshot, captured, captured_energy);
    }

    // The first pass steps a millisecond at a time. A winner worth believing is then walked sample by sample
    // to find where the voice actually lines up.
    if (plausible(best)) {
      const auto first = best.lag > coarse_step ? best.lag - coarse_step : 0;
      const auto last = std::min(max_lag, best.lag + coarse_step);
      for (std::size_t lag = first; lag <= last; ++lag) {
        measure(best, lag, snapshot, captured, captured_energy);
      }
    }

    if (!plausible(best)) {
      return;
    }

    for (std::size_t frame = 0; frame < std::size_t(frames); ++frame) {
      const auto age = best.lag + (std::size_t(frames) - 1 - frame);
      if (age >= snapshot.size()) {
        // Older than anything this process ever sent, so there is nothing here to take away.
        continue;
      }

      const float voice = snapshot[snapshot.size() - 1 - age];
      for (int channel = 0; channel < channels; ++channel) {
        interleaved[frame * std::size_t(channels) + std::size_t(channel)] -= float(best.gain) * voice;
      }
    }
  }

  echo_reference_t &echo_reference() {
    static echo_reference_t reference;

    return reference;
  }

  void suppress_monitor(float *interleaved, int frames, int channels) {
    echo_reference().cancel(interleaved, frames, channels);
  }
}  // namespace duomic
