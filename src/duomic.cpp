/**
 * @file src/duomic.cpp
 * @brief Definitions for the bridge a client's microphone crosses into a Duo session.
 */

// standard includes
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

// local includes
#include "duomic.h"
#include "duomic_protocol.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <array>
  #include <atomic>
  #include <cstring>

  // platform includes
  #include <windows.h>

  // lib includes
  #include <opus/opus.h>

  // local includes
  #include "duomic_echo.h"
  #include "logging.h"

namespace duomic {
  using namespace std::literals;

  namespace {
    /**
     * @brief 'DMC3' read little-endian: the third revision of the layout Duo lays out at the head of a bridge.
     */
    constexpr std::uint32_t bridge_magic = 0x33434D44;

    /**
     * @brief The layout revision this build of Sunshine writes.
     */
    constexpr std::uint32_t bridge_version = 3;

    /**
     * @brief How many slots a bridge holds, as Duo states it in the header.
     *
     * Sixteen slots of one frame each is a third of a second of voice, which is more than the session's mixer
     * needs in hand and little enough that a stalled reader wraps around rather than lags behind.
     */
    constexpr std::uint32_t bridge_slots = 16;

    /**
     * @brief How long a bridge may go without a heartbeat before it is taken for a session that has gone away.
     *
     * Duo beats at the bridge while the session lives. Past this, the slots belong to nobody and writing into
     * them is writing into a dead session's memory.
     */
    constexpr std::uint64_t bridge_stale_after_ms = 1500;

    /**
     * @brief How many frames the bridge will take back to back before it has to wait for the allowance to refill.
     */
    constexpr double burst_frames = 8;

    /**
     * @brief How much allowance refills per millisecond: the fifty frames a second the format sends.
     */
    constexpr double frames_per_millisecond = 0.05;

    /**
     * @brief The head of a bridge, as Duo lays it out.
     *
     * This layout is not Sunshine's to change. Duo creates the mapping, states the session it belongs to, and
     * keeps the heartbeat current; Sunshine only ever fills slots and says who filled them. The sizes below are
     * asserted because the reader on the other end is a separate program reading the same bytes.
     */
    struct alignas(8) bridge_header_t {
      std::uint32_t magic;  ///< 'DMC3', so a mapping left over from something else is not mistaken for a bridge.
      std::uint32_t version;  ///< Which layout the rest of these bytes are in.
      std::uint32_t session_id;  ///< The Windows session this bridge belongs to, which has to be the one Sunshine is running in.
      std::uint32_t slots;  ///< How many slots follow the header.
      volatile LONG sequence;  ///< The number of the last slot a writer filled, and the index the next slot takes.
      volatile LONG writer_pid;  ///< The process that claimed the right to fill the slots, or 0 while nobody has.
      volatile LONGLONG heartbeat;  ///< The tick count at which Duo last said this bridge is alive.
      unsigned char reserved[32];  ///< Left zero by Duo for a later revision of this layout.
    };

    /**
     * @brief One frame of voice, as a bridge holds it.
     */
    struct alignas(8) bridge_slot_t {
      volatile LONG stamp;  ///< Odd while this slot is being filled, the next even value once it holds a whole frame.
      std::uint32_t frames;  ///< How many samples `pcm` holds.
      std::uint64_t written_at;  ///< The tick count at which the frame went in.
      std::int16_t pcm[frame_samples];  ///< Mono samples at the session's 48 kHz.
    };

    /**
     * @brief A whole bridge, as it is mapped into this process.
     */
    struct bridge_t {
      bridge_header_t header;  ///< The head Duo laid out, which says what the rest of these bytes are.
      bridge_slot_t slots[bridge_slots];  ///< The frames a session can hold in hand, indexed by sequence number.
    };

    static_assert(sizeof(bridge_header_t) == 64);
    static_assert(sizeof(bridge_slot_t) == 1936);
    static_assert(sizeof(bridge_t) == 31040);

    /**
     * @brief One process's view of a session's bridge, opened when a frame needs it and dropped when it goes stale.
     */
    class bridge_mapping_t {
    public:
      /**
       * @brief Name the bridge this view will open.
       *
       * @param mapping_name The bridge to open, or nothing to take the one Duo lays out for this Windows session.
       */
      explicit bridge_mapping_t(std::string mapping_name = {}):
          mapping_name {std::move(mapping_name)} {
      }

      bridge_mapping_t(const bridge_mapping_t &) = delete;
      bridge_mapping_t &operator=(const bridge_mapping_t &) = delete;

      /**
       * @brief Unmap and close whatever this view was holding.
       */
      ~bridge_mapping_t() {
        close();
      }

      /**
       * @brief Make sure the bridge is open, and open it if it is not.
       *
       * A bridge that was open and has stopped beating is closed and looked for again, which is how a stream
       * that outlived its Duo session stops writing into it, and how a stream that started before the session's
       * bridge existed begins writing into it as soon as one does.
       *
       * @return `true` when the bridge is open and belongs to a session that is still alive.
       */
      bool open() {
        if (fresh()) {
          return true;
        }

        close();

        if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || session_id == 0) {
          return false;
        }

        const auto name = mapping_name.empty() ? "Global\\DuoMic.Sunshine." + std::to_string(session_id) : mapping_name;
        handle = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
        if (!handle) {
          return false;
        }

        view = static_cast<bridge_t *>(MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(bridge_t)));
        if (!view) {
          close();

          return false;
        }

        if (!fresh()) {
          close();

          return false;
        }

        return true;
      }

      /**
       * @brief The bridge this view holds.
       *
       * @return The mapped bridge, or `nullptr` when there is none open.
       */
      bridge_t *get() const noexcept {
        return view;
      }

    private:
      /**
       * @brief Check that what is mapped here is a bridge, for this session, that is still being kept alive.
       *
       * @return `true` when the bridge may be written to.
       */
      bool fresh() const noexcept {
        if (!view || view->header.magic != bridge_magic || view->header.version != bridge_version || view->header.session_id != session_id || view->header.slots != bridge_slots) {
          return false;
        }

        const auto heartbeat = std::uint64_t(InterlockedCompareExchange64(&view->header.heartbeat, 0, 0));
        const auto now = GetTickCount64();

        return heartbeat <= now && now - heartbeat < bridge_stale_after_ms;
      }

      /**
       * @brief Unmap the bridge and close its handle, leaving nothing mapped.
       */
      void close() noexcept {
        if (view) {
          UnmapViewOfFile(view);
        }
        if (handle) {
          CloseHandle(handle);
        }

        view = nullptr;
        handle = nullptr;
      }

      std::string mapping_name;  ///< The bridge to open, or nothing for the one Duo lays out for this Windows session.
      HANDLE handle {};  ///< Handle to the mapping, once it is open.
      bridge_t *view {};  ///< The mapping, once it is mapped.
      DWORD session_id {};  ///< The Windows session this process is running in.
    };

    /**
     * @brief Which stream, if any, currently holds the pen on a session's bridge.
     *
     * A Windows session has one bridge, so two streams in one process cannot both feed it: whichever forwards
     * the first frame holds it until that stream's bridge goes away with it. The identity is the address of the
     * owning stream's state, which is only ever compared to itself.
     */
    std::atomic<const void *> bridge_owner {};

    /**
     * @brief Whether the process holding a session's writer claim has stopped existing.
     *
     * @param pid The process named in the bridge header.
     * @return `true` when that process cannot be opened, or has exited. A pid that cannot be opened is taken
     *         for gone rather than for a process this one is not allowed to look at: the claim is only ever
     *         held by another sunshine.exe, which this one is entitled to open.
     */
    bool writer_is_gone(LONG pid) {
      HANDLE writer = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
      if (writer == nullptr) {
        return true;
      }

      const bool exited = WaitForSingleObject(writer, 0) == WAIT_OBJECT_0;
      CloseHandle(writer);

      return exited;
    }
  }  // namespace

  /**
   * @brief The state one stream's microphone bridge holds: a bridge to write to, a decoder, and the frame
   *        numbers it has already taken.
   */
  struct microphone_t::impl_t {
    /**
     * @param mapping_name The bridge to write to, or nothing for the one Duo lays out for this Windows session.
     */
    explicit impl_t(std::string mapping_name):
        bridge {std::move(mapping_name)} {
    }

    /**
     * @brief Give up the claim on the bridge, and destroy the decoder.
     */
    ~impl_t() {
      const void *owner = this;
      if (bridge_owner.compare_exchange_strong(owner, nullptr) && bridge.get()) {
        InterlockedCompareExchange(&bridge.get()->header.writer_pid, 0, LONG(GetCurrentProcessId()));
      }

      if (decoder) {
        opus_decoder_destroy(decoder);
      }
    }

    /**
     * @brief Decode one frame and fill the next slot with it.
     *
     * @param payload The control-stream payload holding the frame.
     */
    void submit(std::string_view payload) {
      if (!bridge.open()) {
        if (!warned_no_bridge) {
          warned_no_bridge = true;
          BOOST_LOG(debug) << "The client sent microphone audio, but no Duo session is waiting for it"sv;
        }

        return;
      }

      frame_t frame {};
      if (!parse({reinterpret_cast<const unsigned char *>(payload.data()), payload.size()}, frame) || (have_sequence && !newer(frame.sequence, last_sequence))) {
        return;
      }

      // The format sends fifty frames a second and a bridge holds sixteen slots. A client that sends faster
      // than its own cadence has the surplus refused, so that a flood cannot push a session's own audio out of
      // the ring.
      const auto now = GetTickCount64();
      allowance = (std::min) (burst_frames, allowance + double(now - allowance_time) * frames_per_millisecond);
      allowance_time = now;
      if (allowance < 1) {
        return;
      }
      allowance -= 1;

      const void *owner = nullptr;
      if (!bridge_owner.compare_exchange_strong(owner, this) && owner != this) {
        return;
      }

      const auto pid = LONG(GetCurrentProcessId());
      auto writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, 0);
      if (writer != 0 && writer != pid) {
        // A claim left behind by a process that no longer exists is held by nobody. Duo stops a sunshine.exe
        // with TerminateProcess rather than asking it to leave, and a stream that ends that way never reaches
        // the code that gives the claim back. Without this, the next sunshine.exe started in the same session
        // - and Duo restarts it whenever an instance's configuration changes - would be refused a bridge whose
        // only writer has been dead since its client went away.
        if (writer_is_gone(writer)) {
          writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, writer);
        }

        if (writer != pid) {
          if (!warned_other_writer) {
            warned_other_writer = true;
            BOOST_LOG(warning) << "Another process is already the microphone for this Duo session"sv;
          }

          return;
        }
      }

      if (!decoder) {
        int error = OPUS_OK;
        decoder = opus_decoder_create(48000, 1, &error);
        if (!decoder || error != OPUS_OK) {
          BOOST_LOG(warning) << "Couldn't create the microphone decoder"sv;

          return;
        }
      }

      // The frame size comes from the format and never from the frame, so a stated length cannot make the
      // decoder write past the samples it was given.
      const auto decoded = opus_decode(decoder, frame.opus.data(), int(frame.opus.size()), pcm.data(), frame_samples, 0);
      if (decoded != frame_samples) {
        return;
      }

      have_sequence = true;
      last_sequence = frame.sequence;

      auto &header = bridge.get()->header;
      const auto sequence = std::uint32_t(InterlockedCompareExchange(&header.sequence, 0, 0)) + 1;
      auto &slot = bridge.get()->slots[sequence % bridge_slots];

      // A slot is read while it is being written, so the stamp says whether what is in it is a whole frame:
      // odd while it is being filled, the next even value once it is.
      InterlockedExchange(&slot.stamp, LONG(sequence * 2 + 1));
      slot.frames = frame_samples;
      slot.written_at = now;
      std::memcpy(slot.pcm, pcm.data(), sizeof(slot.pcm));

      // Whatever goes into a session comes back in the audio captured from it, so it is kept as a reference to
      // take back out.
      echo_reference().record(pcm.data(), frame_samples);

      MemoryBarrier();
      InterlockedExchange(&slot.stamp, LONG(sequence * 2 + 2));
      InterlockedExchange(&header.sequence, LONG(sequence));

      if (!forwarded_any) {
        forwarded_any = true;
        BOOST_LOG(debug) << "Forwarding the client's microphone into the Duo session"sv;
      }
    }

    bridge_mapping_t bridge;  ///< This stream's view of the session's bridge.
    OpusDecoder *decoder {};  ///< The mono 48 kHz decoder, created on the first frame that needs one.
    bool have_sequence {};  ///< Whether a frame has been accepted, so whether a sequence number has a predecessor to be late against.
    std::uint16_t last_sequence {};  ///< The sequence number of the last frame accepted.
    double allowance = burst_frames;  ///< Frames this stream may still write before it has to wait.
    std::uint64_t allowance_time = GetTickCount64();  ///< The tick count the allowance was last refilled at.
    std::array<std::int16_t, frame_samples> pcm {};  ///< The samples one frame decodes into.
    bool warned_no_bridge {};  ///< Whether the absence of a bridge has been mentioned yet.
    bool warned_other_writer {};  ///< Whether another process holding the bridge has been mentioned yet.
    bool forwarded_any {};  ///< Whether a frame has ever been written, so that the first one is worth mentioning.
  };

  bool available() {
    bridge_mapping_t bridge;

    return bridge.open();
  }

  #ifdef SUNSHINE_TESTS
  namespace tests {
    /**
     * @brief Whether a bridge by the name given is laid out, for this Windows session, and still beating.
     *
     * @param mapping_name The bridge to look for, in the form `OpenFileMapping` takes it.
     * @return What `available()` answers for a bridge laid out under that name.
     */
    bool bridge_is_live(const std::string &mapping_name) {
      bridge_mapping_t bridge {mapping_name};

      return bridge.open();
    }
  }  // namespace tests
  #endif
}  // namespace duomic
#else
namespace duomic {
  /**
   * @brief Nothing, because nowhere else has a bridge for a client's microphone to cross into.
   */
  struct microphone_t::impl_t {
    /**
     * @param mapping_name Ignored: nowhere else has a bridge to write to.
     */
    explicit impl_t(std::string mapping_name) {
      (void) mapping_name;
    }

    /**
     * @brief Refuse the frame: nowhere else has a bridge to write to.
     *
     * @param payload Ignored.
     */
    void submit(std::string_view payload) {
      (void) payload;
    }
  };

  bool available() {
    return false;
  }
}  // namespace duomic
#endif

namespace duomic {
  microphone_t::microphone_t():
      state {std::make_unique<impl_t>(std::string {})} {
  }

  microphone_t::microphone_t(std::string mapping_name):
      state {std::make_unique<impl_t>(std::move(mapping_name))} {
  }

  microphone_t::~microphone_t() = default;

  void microphone_t::submit(std::string_view packet) {
    state->submit(packet);
  }
}  // namespace duomic
