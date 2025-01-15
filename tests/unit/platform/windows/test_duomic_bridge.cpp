/**
 * @file tests/unit/platform/windows/test_duomic_bridge.cpp
 * @brief Tests for filling a Duo session's microphone bridge with the voice a client sent.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <cstdint>
  #include <cstring>
  #include <string>
  #include <vector>

  // platform includes
  #include <windows.h>

  // lib includes
  #include <opus/opus.h>

  // local includes
  #include <src/duomic.h>
  #include <src/duomic_protocol.h>

namespace duomic::tests {
  /**
   * @brief Whether a bridge by the name given is laid out, for this Windows session, and still beating.
   *
   * @param mapping_name The bridge to look for.
   * @return What `available()` answers for a bridge laid out under that name.
   */
  bool bridge_is_live(const std::string &mapping_name);
}  // namespace duomic::tests

namespace {
  /**
   * @brief The head of a bridge, stated here rather than read out of Sunshine.
   *
   * The program on the other end of the mapping states this layout too, and neither of them can change it
   * without the other. Restating it here is what makes a test able to say that what Sunshine wrote is what
   * Duo will read, rather than restating Sunshine's own answer to itself.
   */
  struct alignas(8) bridge_header_t {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t session_id;
    std::uint32_t slots;
    volatile LONG sequence;
    volatile LONG writer_pid;
    volatile LONGLONG heartbeat;
    unsigned char reserved[32];
  };

  /**
   * @brief One frame of voice, as a bridge holds it.
   */
  struct alignas(8) bridge_slot_t {
    volatile LONG stamp;
    std::uint32_t frames;
    std::uint64_t written_at;
    std::int16_t pcm[duomic::frame_samples];
  };

  /**
   * @brief A whole bridge.
   */
  struct bridge_t {
    bridge_header_t header;
    bridge_slot_t slots[16];
  };

  static_assert(sizeof(bridge_header_t) == 64);
  static_assert(sizeof(bridge_slot_t) == 1936);
  static_assert(sizeof(bridge_t) == 31040);

  /**
   * @brief The values Duo states at the head of a bridge it lays out.
   */
  constexpr std::uint32_t bridge_magic = 0x33434D44;
  constexpr std::uint32_t bridge_version = 3;
  constexpr std::uint32_t bridge_slots = 16;

  /**
   * @brief The Windows session this test process is running in.
   *
   * @return The session ID a bridge has to name to be this process's to write.
   */
  DWORD current_session() {
    DWORD session_id {};
    ProcessIdToSessionId(GetCurrentProcessId(), &session_id);

    return session_id;
  }

  /**
   * @brief A bridge laid out the way Duo lays one out, for one test to hand to Sunshine.
   */
  class bridge_fixture_t {
  public:
    /**
     * @param name The name to lay the bridge out under, in the local namespace this process can reach.
     */
    explicit bridge_fixture_t(std::string name):
        name {std::move(name)} {
      mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(bridge_t), this->name.c_str());
      if (mapping) {
        view = static_cast<bridge_t *>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(bridge_t)));
      }

      reset();
    }

    bridge_fixture_t(const bridge_fixture_t &) = delete;
    bridge_fixture_t &operator=(const bridge_fixture_t &) = delete;

    ~bridge_fixture_t() {
      if (view) {
        UnmapViewOfFile(view);
      }
      if (mapping) {
        CloseHandle(mapping);
      }
    }

    /**
     * @brief The bridge as it was laid out, to be read and to be changed between submissions.
     *
     * @return The mapped bridge, or `nullptr` if the mapping could not be made.
     */
    bridge_t *bridge() const {
      return view;
    }

    /**
     * @brief Lay the bridge out again: nothing written, and beating right now.
     */
    void reset() {
      if (!view) {
        return;
      }

      std::memset(view, 0, sizeof(*view));
      view->header.magic = bridge_magic;
      view->header.version = bridge_version;
      view->header.session_id = current_session();
      view->header.slots = bridge_slots;
      view->header.heartbeat = LONGLONG(GetTickCount64());
    }

    /**
     * @brief Stop the bridge beating, the way a session that went away leaves it.
     */
    void stop_beating() {
      if (view) {
        view->header.heartbeat = LONGLONG(GetTickCount64() - 2000);
      }
    }

    /**
     * @brief The name to hand to Sunshine so it opens this bridge.
     *
     * @return The mapping's name.
     */
    const std::string &mapping_name() const {
      return name;
    }

  private:
    std::string name;
    HANDLE mapping {};
    bridge_t *view {};
  };

  /**
   * @brief A voice to send through the bridge, deterministic so a test can say what came out the other end.
   *
   * @param seed Where the generator starts, so that two frames of a test are not the same frame.
   * @return One frame's worth of samples.
   */
  std::vector<std::int16_t> voice(std::uint32_t seed) {
    std::vector<std::int16_t> pcm(duomic::frame_samples);

    std::uint32_t state = seed;
    for (auto &sample : pcm) {
      state = state * 1664525U + 1013904223U;
      sample = std::int16_t(int(state >> 16U % 60000U) - 30000);
    }

    return pcm;
  }

  /**
   * @brief Encode one frame the way a client's encoder does, to be put on the wire.
   *
   * @param pcm The samples to encode.
   * @return The encoded bytes.
   */
  std::vector<unsigned char> encode(const std::vector<std::int16_t> &pcm) {
    int error = OPUS_OK;
    auto encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &error);
    if (!encoder) {
      return {};
    }

    std::vector<unsigned char> encoded(duomic::max_opus_bytes);
    const auto written = opus_encode(encoder, pcm.data(), duomic::frame_samples, encoded.data(), int(encoded.size()));
    opus_encoder_destroy(encoder);

    if (written <= 0) {
      return {};
    }

    encoded.resize(std::size_t(written));

    return encoded;
  }

  /**
   * @brief Decode one frame the same way, to compare against what the bridge was given.
   *
   * @param encoded The encoded bytes.
   * @return The samples a decoder makes of them.
   */
  std::vector<std::int16_t> decode(const std::vector<unsigned char> &encoded) {
    int error = OPUS_OK;
    auto decoder = opus_decoder_create(48000, 1, &error);
    if (!decoder) {
      return {};
    }

    std::vector<std::int16_t> pcm(std::size_t(duomic::frame_samples));
    const auto decoded = opus_decode(decoder, encoded.data(), int(encoded.size()), pcm.data(), duomic::frame_samples, 0);
    opus_decoder_destroy(decoder);

    if (decoded != duomic::frame_samples) {
      return {};
    }

    return pcm;
  }

  /**
   * @brief A whole control-stream payload: the frame header and the encoded bytes after it.
   *
   * @param sequence The frame's sequence number.
   * @param encoded The encoded bytes to carry.
   * @return The payload a client would send.
   */
  std::string mic_frame(std::uint16_t sequence, const std::vector<unsigned char> &encoded) {
    const auto timestamp = std::uint32_t(sequence) * duomic::frame_samples;
    const auto opus_bytes = std::uint16_t(encoded.size());

    std::string payload;
    payload.push_back(char(sequence >> 8));
    payload.push_back(char(sequence & 0xFF));
    payload.push_back(char(opus_bytes >> 8));
    payload.push_back(char(opus_bytes & 0xFF));
    payload.push_back(char(timestamp >> 24));
    payload.push_back(char((timestamp >> 16) & 0xFF));
    payload.push_back(char((timestamp >> 8) & 0xFF));
    payload.push_back(char(timestamp & 0xFF));
    payload.insert(payload.end(), encoded.begin(), encoded.end());

    return payload;
  }

  /**
   * @brief A name for a bridge, different for every test so that they cannot see each other's.
   *
   * @param which The test's own number.
   * @return A name in the local namespace, which needs no service privileges to lay out.
   */
  std::string bridge_name(int which) {
    return "Local\\DuoMicBridgeTest." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(which);
  }
}  // namespace

TEST(DuomicBridgeTest, FillsTheNextSlotWithTheFrameTheClientSent) {
  const bridge_fixture_t bridge {bridge_name(1)};
  const auto encoded = encode(voice(0x12345678U));
  ASSERT_FALSE(encoded.empty());

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0, encoded));

  auto *view = bridge.bridge();
  ASSERT_NE(view, nullptr);
  EXPECT_EQ(view->header.sequence, 1);
  EXPECT_EQ(view->header.writer_pid, LONG(GetCurrentProcessId()));

  // The slot the frame went into is the one the sequence numbers, and it says it holds a whole frame.
  const auto &slot = view->slots[1 % bridge_slots];
  EXPECT_EQ(slot.stamp, 4);
  EXPECT_EQ(slot.frames, std::uint32_t(duomic::frame_samples));
  EXPECT_GT(slot.written_at, 0U);

  const auto expected = decode(encoded);
  ASSERT_FALSE(expected.empty());
  EXPECT_TRUE(std::equal(expected.begin(), expected.end(), slot.pcm));
}

TEST(DuomicBridgeTest, RefusesABridgeThatStoppedBeating) {
  bridge_fixture_t bridge {bridge_name(2)};
  bridge.stop_beating();

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0, encode(voice(0x12345678U))));

  EXPECT_EQ(bridge.bridge()->header.sequence, 0);
  EXPECT_EQ(bridge.bridge()->header.writer_pid, 0);
}

TEST(DuomicBridgeTest, RefusesABridgeThatIsNotThisLayout) {
  const auto encoded = encode(voice(0x12345678U));

  auto refuses_a_spoiled_bridge = [&](int which, const auto &spoil) {
    bridge_fixture_t bridge {bridge_name(which)};
    spoil(*bridge.bridge());

    duomic::microphone_t microphone {bridge.mapping_name()};
    microphone.submit(mic_frame(0, encoded));

    EXPECT_EQ(bridge.bridge()->header.sequence, 0);
  };

  refuses_a_spoiled_bridge(3, [](bridge_t &bridge) {
    bridge.header.magic ^= 0xFFU;
  });
  refuses_a_spoiled_bridge(4, [](bridge_t &bridge) {
    bridge.header.version += 1;
  });
  refuses_a_spoiled_bridge(5, [](bridge_t &bridge) {
    bridge.header.slots += 1;
  });
}

TEST(DuomicBridgeTest, RefusesABridgeThatBelongsToAnotherWindowsSession) {
  bridge_fixture_t bridge {bridge_name(6)};
  bridge.bridge()->header.session_id = current_session() + 1;

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0, encode(voice(0x12345678U))));

  EXPECT_EQ(bridge.bridge()->header.sequence, 0);
}

TEST(DuomicBridgeTest, RefusesABridgeAnotherProcessAlreadyWrites) {
  bridge_fixture_t bridge {bridge_name(7)};
  bridge.bridge()->header.writer_pid = 4;

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0, encode(voice(0x12345678U))));

  EXPECT_EQ(bridge.bridge()->header.sequence, 0);
  EXPECT_EQ(bridge.bridge()->header.writer_pid, 4);
}

TEST(DuomicBridgeTest, TakesTheBridgeFromAWriterThatHasGone) {
  bridge_fixture_t bridge {bridge_name(14)};

  // A sunshine.exe that Duo stops with TerminateProcess never gives the claim back, and Duo restarts
  // sunshine.exe whenever an instance's configuration changes. A session whose host was restarted mid-stream
  // has to be able to take a microphone again without the session being rebuilt, so a claim whose process has
  // stopped existing is not treated as held.
  bridge.bridge()->header.writer_pid = 0x7FFFFFFF;

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0, encode(voice(0x12345678U))));

  EXPECT_EQ(bridge.bridge()->header.sequence, 1);
  EXPECT_EQ(bridge.bridge()->header.writer_pid, LONG(GetCurrentProcessId()));
}

TEST(DuomicBridgeTest, DropsAFrameItAlreadyWroteAndOneThatArrivedLate) {
  const bridge_fixture_t bridge {bridge_name(8)};
  const auto encoded = encode(voice(0x12345678U));

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit(mic_frame(0xFFFE, encoded));
  EXPECT_EQ(bridge.bridge()->header.sequence, 1);

  // The same frame again, and one that arrived behind the last one written, are both refused.
  microphone.submit(mic_frame(0xFFFE, encoded));
  microphone.submit(mic_frame(0xFFFD, encoded));
  EXPECT_EQ(bridge.bridge()->header.sequence, 1);

  // A sequence that has wrapped past 0xFFFF is still ahead of the last one written, not behind it.
  microphone.submit(mic_frame(0xFFFF, encoded));
  microphone.submit(mic_frame(0, encoded));
  EXPECT_EQ(bridge.bridge()->header.sequence, 3);
}

TEST(DuomicBridgeTest, RefusesFramesFasterThanTheFormatSends) {
  const bridge_fixture_t bridge {bridge_name(9)};

  duomic::microphone_t microphone {bridge.mapping_name()};
  for (int sequence = 0; sequence < 20; ++sequence) {
    microphone.submit(mic_frame(std::uint16_t(sequence), encode(voice(std::uint32_t(sequence)))));
  }

  // The format sends fifty frames a second and the bridge holds sixteen slots, so a client that sends twenty
  // at once gets the surplus refused rather than allowed to push the session's own audio out of the ring.
  EXPECT_GE(bridge.bridge()->header.sequence, 8);
  EXPECT_LE(bridge.bridge()->header.sequence, 10);
}

TEST(DuomicBridgeTest, HandsTheBridgeToTheNextStreamWhenTheFirstEnds) {
  const bridge_fixture_t bridge {bridge_name(10)};
  const auto encoded = encode(voice(0x12345678U));

  {
    duomic::microphone_t first {bridge.mapping_name()};
    first.submit(mic_frame(0, encoded));
    EXPECT_EQ(bridge.bridge()->header.sequence, 1);

    // A second stream in the same process cannot also feed one session's bridge.
    duomic::microphone_t second {bridge.mapping_name()};
    second.submit(mic_frame(1, encoded));
    EXPECT_EQ(bridge.bridge()->header.sequence, 1);
  }

  duomic::microphone_t third {bridge.mapping_name()};
  third.submit(mic_frame(2, encoded));
  EXPECT_EQ(bridge.bridge()->header.sequence, 2);
}

TEST(DuomicBridgeTest, GivesUpTheWriterClaimWhenTheStreamEnds) {
  const bridge_fixture_t bridge {bridge_name(11)};
  const auto encoded = encode(voice(0x12345678U));

  {
    duomic::microphone_t microphone {bridge.mapping_name()};
    microphone.submit(mic_frame(0, encoded));
    EXPECT_EQ(bridge.bridge()->header.writer_pid, LONG(GetCurrentProcessId()));
  }

  EXPECT_EQ(bridge.bridge()->header.writer_pid, 0);
}

TEST(DuomicBridgeTest, RefusesAPayloadThatIsNotAFrame) {
  const bridge_fixture_t bridge {bridge_name(12)};

  duomic::microphone_t microphone {bridge.mapping_name()};
  microphone.submit({});
  microphone.submit("not a frame at all");
  microphone.submit(std::string(8, '\0'));

  EXPECT_EQ(bridge.bridge()->header.sequence, 0);
  EXPECT_EQ(bridge.bridge()->header.writer_pid, 0);
}

TEST(DuomicBridgeTest, TakesABridgeOnlyWhileItIsStillBeating) {
  bridge_fixture_t bridge {bridge_name(13)};

  EXPECT_TRUE(duomic::tests::bridge_is_live(bridge.mapping_name()));

  bridge.stop_beating();
  EXPECT_FALSE(duomic::tests::bridge_is_live(bridge.mapping_name()));

  bridge.reset();
  EXPECT_TRUE(duomic::tests::bridge_is_live(bridge.mapping_name()));

  // A bridge nobody laid out is not live, and neither is one that belongs to another session.
  EXPECT_FALSE(duomic::tests::bridge_is_live(bridge_name(14)));

  bridge_fixture_t other {bridge_name(15)};
  other.bridge()->header.session_id = current_session() + 1;
  EXPECT_FALSE(duomic::tests::bridge_is_live(other.mapping_name()));
}
#endif
