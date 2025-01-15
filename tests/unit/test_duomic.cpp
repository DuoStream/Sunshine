/**
 * @file tests/unit/test_duomic.cpp
 * @brief Tests for the microphone frame a client puts on the control stream, and for taking that same voice
 *        back out of the host audio that goes to the client.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include <src/duomic_echo.h>
#include <src/duomic_protocol.h>

namespace {
  /**
   * @brief Turn a signed 16-bit sample into the float a capture buffer carries, the way the reference does.
   *
   * @param sample The sample as it came out of a decoder.
   * @return The same sample as a float in the range a capture buffer holds.
   */
  float to_float(std::int16_t sample) {
    return float(sample) * (1.0f / 32768.0f);
  }

  /**
   * @brief A deterministic stand-in for a voice.
   *
   * Noise, so that it has one place to be recognised at rather than a period it can be mistaken for itself at.
   *
   * @param samples How many samples to produce.
   * @param seed Where the generator starts, so two calls can be given voices that do not resemble each other.
   * @return Samples at the session's 48 kHz.
   */
  std::vector<std::int16_t> voice(int samples, std::uint32_t seed) {
    std::vector<std::int16_t> pcm(samples);

    std::uint32_t state = seed;
    for (auto &sample : pcm) {
      state = state * 1664525U + 1013904223U;
      sample = std::int16_t(int(state >> 16U % 60000U) - 30000);
    }

    return pcm;
  }

  /**
   * @brief How many samples a voice is averaged over to make it look like one that has been through a mixer.
   *
   * Averaged this widely, a voice still looks like itself a millisecond either side of where it is, which is
   * what the search's first pass needs in order to get close enough to walk in sample by sample.
   */
  constexpr int smoothing_samples = 160;

  /**
   * @brief Smooth a voice, so that a delay a few samples off still lines up with it.
   *
   * @param pcm The voice to smooth.
   * @return The smoothed voice, with the first `smoothing_samples` samples left out.
   */
  std::vector<std::int16_t> smoothed(const std::vector<std::int16_t> &pcm) {
    std::vector<std::int16_t> out;
    out.reserve(pcm.size());

    std::int64_t running {};
    for (std::size_t i = 0; i < pcm.size(); ++i) {
      running += pcm[i];
      if (i >= std::size_t(smoothing_samples)) {
        running -= pcm[i - std::size_t(smoothing_samples)];
      }
      if (i >= std::size_t(smoothing_samples)) {
        out.push_back(std::int16_t(running / smoothing_samples));
      }
    }

    return out;
  }

  /**
   * @brief Lay a recorded voice into a capture buffer as the session would have played it back.
   *
   * @param recorded The voice this process sent to the session, newest sample last.
   * @param frames How many frames the capture buffer holds.
   * @param lag How far behind the newest recorded sample the newest captured sample is.
   * @param channels Channels to fill, each carrying the same voice.
   * @return The capture buffer, interleaved by channel.
   */
  std::vector<float> capture_of(const std::vector<std::int16_t> &recorded, int frames, int lag, int channels = 1) {
    std::vector<float> captured(std::size_t(frames) * std::size_t(channels));

    for (int frame = 0; frame < frames; ++frame) {
      const auto age = std::size_t(lag + (frames - 1 - frame));
      const auto sample = to_float(recorded[recorded.size() - 1 - age]);
      for (int channel = 0; channel < channels; ++channel) {
        captured[std::size_t(frame) * std::size_t(channels) + std::size_t(channel)] = sample;
      }
    }

    return captured;
  }

  /**
   * @brief The largest sample in a capture buffer, whichever channel it is in.
   *
   * @param captured The buffer to look through.
   * @return The largest absolute sample in it.
   */
  float loudest(const std::vector<float> &captured) {
    float loudest {};
    for (const auto sample : captured) {
      loudest = std::max(loudest, std::abs(sample));
    }

    return loudest;
  }

  /**
   * @brief Lay out the eight header bytes a microphone frame starts with.
   *
   * @param sequence The frame's sequence number.
   * @param timestamp The frame's sample count.
   * @param opus_bytes How many encoded bytes follow the header.
   * @return The header, big-endian, as the format states it.
   */
  std::vector<unsigned char> header(std::uint16_t sequence, std::uint32_t timestamp, std::uint16_t opus_bytes) {
    return {
      static_cast<unsigned char>(sequence >> 8),
      static_cast<unsigned char>(sequence & 0xFF),
      static_cast<unsigned char>(opus_bytes >> 8),
      static_cast<unsigned char>(opus_bytes & 0xFF),
      static_cast<unsigned char>(timestamp >> 24),
      static_cast<unsigned char>((timestamp >> 16) & 0xFF),
      static_cast<unsigned char>((timestamp >> 8) & 0xFF),
      static_cast<unsigned char>(timestamp & 0xFF),
    };
  }

  /**
   * @brief A whole microphone frame: the header and some encoded bytes after it.
   *
   * @param sequence The frame's sequence number.
   * @param payload The encoded bytes to carry.
   * @return The frame as a control-stream payload.
   */
  std::vector<unsigned char> frame(std::uint16_t sequence, std::string_view payload) {
    auto bytes = header(sequence, std::uint32_t(sequence) * duomic::frame_samples, std::uint16_t(payload.size()));
    bytes.insert(bytes.end(), payload.begin(), payload.end());

    return bytes;
  }
}  // namespace

TEST(DuomicWireTest, StatesTheNumbersTheFormatAgreedTo) {
  // These are the values the moonlight-mic wire format allocates, and a client patched to the same document
  // has them written into its own header. They are pinned here so that a change on one side has to be made
  // against the document rather than in passing.
  EXPECT_EQ(duomic::packet_type, 0x5510);
  EXPECT_EQ(duomic::host_feature, 0x100);
  EXPECT_EQ(duomic::client_feature, 0x04);
  EXPECT_EQ(duomic::frame_samples, 960);
  EXPECT_EQ(duomic::max_opus_bytes, 1500U);
}

TEST(DuomicWireTest, ReadsAWholeFrame) {
  const auto bytes = frame(7, "opusopus");
  duomic::frame_t parsed {};

  ASSERT_TRUE(duomic::parse(bytes, parsed));
  EXPECT_EQ(parsed.sequence, 7);
  EXPECT_EQ(parsed.timestamp, 7U * duomic::frame_samples);
  ASSERT_EQ(parsed.opus.size(), 8U);
  EXPECT_TRUE(std::equal(parsed.opus.begin(), parsed.opus.end(), reinterpret_cast<const unsigned char *>("opusopus")));
}

TEST(DuomicWireTest, ReadsTheLargestFrameTheFormatAllows) {
  const std::vector<unsigned char> payload(duomic::max_opus_bytes, 'x');
  const auto bytes = frame(0, std::string_view {reinterpret_cast<const char *>(payload.data()), payload.size()});
  duomic::frame_t parsed {};

  ASSERT_TRUE(duomic::parse(bytes, parsed));
  EXPECT_EQ(parsed.opus.size(), duomic::max_opus_bytes);
}

TEST(DuomicWireTest, RefusesAFrameShorterThanItsHeader) {
  duomic::frame_t parsed {};

  // A header with nothing after it states a payload of zero, which is not a frame.
  EXPECT_FALSE(duomic::parse(header(1, 0, 0), parsed));

  const std::vector<unsigned char> shorter {0x00, 0x01};
  EXPECT_FALSE(duomic::parse(shorter, parsed));
}

TEST(DuomicWireTest, RefusesAFrameBiggerThanTheFormatAllows) {
  const std::vector<unsigned char> payload(duomic::max_opus_bytes + 1, 'x');
  const auto bytes = frame(1, std::string_view {reinterpret_cast<const char *>(payload.data()), payload.size()});
  duomic::frame_t parsed {};

  EXPECT_FALSE(duomic::parse(bytes, parsed));
}

TEST(DuomicWireTest, RefusesAFrameWhoseStatedLengthDisagreesWithWhatArrived) {
  duomic::frame_t parsed {};

  // The header says eight bytes arrived and only four did.
  auto short_frame = header(1, 0, 8);
  short_frame.insert(short_frame.end(), 4, 'x');
  EXPECT_FALSE(duomic::parse(short_frame, parsed));

  // The header says four bytes arrived and eight did.
  auto long_frame = header(1, 0, 4);
  long_frame.insert(long_frame.end(), 8, 'x');
  EXPECT_FALSE(duomic::parse(long_frame, parsed));

  // The header states no payload at all, and bytes arrived anyway.
  auto empty_frame = header(1, 0, 0);
  empty_frame.insert(empty_frame.end(), 8, 'x');
  EXPECT_FALSE(duomic::parse(empty_frame, parsed));
}

TEST(DuomicWireTest, ReadsTheHeaderAsBigEndian) {
  const std::vector<unsigned char> bytes {0x12, 0x34, 0x00, 0x01, 0xDE, 0xAD, 0xBE, 0xEF, 'x'};
  duomic::frame_t parsed {};

  ASSERT_TRUE(duomic::parse(bytes, parsed));
  EXPECT_EQ(parsed.sequence, 0x1234);
  EXPECT_EQ(parsed.timestamp, 0xDEADBEEFU);
  EXPECT_EQ(parsed.opus.size(), 1U);
}

TEST(DuomicWireTest, TellsAFollowingSequenceFromALateOneAcrossTheWrap) {
  EXPECT_TRUE(duomic::newer(1, 0));
  EXPECT_TRUE(duomic::newer(0, 0xFFFF));
  EXPECT_TRUE(duomic::newer(0x7FFF, 0));

  EXPECT_FALSE(duomic::newer(0, 0));
  EXPECT_FALSE(duomic::newer(0, 1));
  EXPECT_FALSE(duomic::newer(0xFFFF, 0));
  EXPECT_FALSE(duomic::newer(0x8000, 0));
}

TEST(DuomicWireTest, AllowsOnlyAnAdvertisedClientOnAnEncryptedControlStream) {
  EXPECT_TRUE(duomic::allowed(duomic::client_feature, 13, true));

  // A client that never said it could send a microphone.
  EXPECT_FALSE(duomic::allowed(0, 13, true));

  // A control stream that is not the encrypted one, and a payload that never went through one.
  EXPECT_FALSE(duomic::allowed(duomic::client_feature, 12, true));
  EXPECT_FALSE(duomic::allowed(duomic::client_feature, 13, false));

  // The bit is looked for, not the whole value: a client advertising other features still advertises this one.
  EXPECT_TRUE(duomic::allowed(duomic::client_feature | 0x01, 13, true));
}

TEST(DuomicEchoTest, DoesNothingUntilAVoiceHasBeenSent) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  auto captured = capture_of(recorded, 1920, 960);
  const auto as_it_arrived = captured;

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, as_it_arrived);
}

TEST(DuomicEchoTest, TakesTheSentVoiceOutOfTheCapturedAudio) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  // The session played back exactly what it was given, a whole number of milliseconds behind it.
  auto captured = capture_of(recorded, 1920, 960);
  ASSERT_GT(loudest(captured), 0.05f);

  reference.cancel(captured.data(), 1920, 1);

  // The voice was the whole of the capture, and it was the voice the reference holds, so what is left is the
  // arithmetic that did not come out even.
  EXPECT_LT(loudest(captured), 1e-6f);
}

TEST(DuomicEchoTest, FindsADelayThatIsNotOnTheSearchsSteps) {
  duomic::echo_reference_t reference;
  const auto recorded = smoothed(voice(12000, 0x12345678U));
  reference.record(recorded.data(), int(recorded.size()));

  // 1000 samples is not a multiple of the step the first pass searches at, so it can only be reached by
  // walking in from the nearest candidate the first pass did try.
  constexpr int frames = 1920;
  constexpr int lag = 1000;
  auto captured = capture_of(recorded, frames, lag);
  ASSERT_GT(loudest(captured), 0.05f);

  reference.cancel(captured.data(), frames, 1);

  EXPECT_LT(loudest(captured), 1e-4f);
}

TEST(DuomicEchoTest, TakesTheSentVoiceOutOfBothChannels) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  auto captured = capture_of(recorded, 1920, 960, 2);
  ASSERT_GT(loudest(captured), 0.05f);

  reference.cancel(captured.data(), 1920, 2);

  EXPECT_LT(loudest(captured), 1e-6f);
}

TEST(DuomicEchoTest, TakesTheVoiceOutOfTheWholeBufferAndNotOnlyTheWindowItSearched) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(12000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  // The search only looks at the newest 20 ms, but the delay it found applies to everything in front of that
  // too, and the whole buffer has to go quiet.
  auto captured = capture_of(recorded, 4800, 960);
  ASSERT_GT(loudest(captured), 0.05f);

  reference.cancel(captured.data(), 4800, 1);

  EXPECT_LT(loudest(captured), 1e-6f);
}

TEST(DuomicEchoTest, LeavesAudioThatIsNotTheSentVoiceAlone) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  // A session's speaker full of something else: a different voice, at the same level, at the same delay.
  auto captured = capture_of(voice(8000, 0x87654321U), 1920, 960);
  const auto as_it_arrived = captured;
  ASSERT_GT(loudest(captured), 0.05f);

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, as_it_arrived);
}

TEST(DuomicEchoTest, LeavesASilentCaptureAlone) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  std::vector<float> captured(1920, 0.0f);

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, std::vector<float>(1920, 0.0f));
}

TEST(DuomicEchoTest, StopsCancellingOnceTheVoiceHasGoneQuiet) {
  // A short window stands in for the production one so that the test does not have to wait a second out.
  duomic::echo_reference_t reference {std::chrono::milliseconds {10}};
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds {30});

  auto captured = capture_of(recorded, 1920, 960);
  const auto as_it_arrived = captured;

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, as_it_arrived);
}

TEST(DuomicEchoTest, IgnoresABufferTooShortToHaveAWindowInIt) {
  duomic::echo_reference_t reference;
  const auto recorded = voice(8000, 0x12345678U);
  reference.record(recorded.data(), int(recorded.size()));

  auto captured = capture_of(recorded, 959, 960);
  const auto as_it_arrived = captured;

  reference.cancel(captured.data(), 959, 1);

  EXPECT_EQ(captured, as_it_arrived);
}

TEST(DuomicEchoTest, IgnoresAReferenceWithNothingRecordedIntoIt) {
  duomic::echo_reference_t reference;

  // Nothing was ever sent, so there is nothing to line the capture up against, however long the buffer is.
  std::vector<float> captured(1920, 0.25f);
  const auto as_it_arrived = captured;

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, as_it_arrived);
}

TEST(DuomicEchoTest, RecordsNothingWhenThereIsNothingToRecord) {
  duomic::echo_reference_t reference;

  reference.record(nullptr, 960);
  reference.record(voice(960, 0x12345678U).data(), 0);

  std::vector<float> captured(1920, 0.25f);
  const auto as_it_arrived = captured;

  reference.cancel(captured.data(), 1920, 1);

  EXPECT_EQ(captured, as_it_arrived);
}
