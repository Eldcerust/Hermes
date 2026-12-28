/**
 * @file src/platform/linux/audio.cpp
 * @brief Definitions for audio control on Linux.
 */
// standard includes
#include <bitset>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

// lib includes
#include <boost/regex.hpp>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/linux/session_audio.h"
#include "src/thread_safe.h"

namespace platf {
  using namespace std::literals;

  constexpr pa_channel_position_t position_mapping[] {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT,
  };

  std::string to_string(const char *name, const std::uint8_t *mapping, int channels) {
    std::stringstream ss;

    ss << "rate=48000 sink_name="sv << name << " format=float channels="sv << channels << " channel_map="sv;
    std::for_each_n(mapping, channels - 1, [&ss](std::uint8_t pos) {
      ss << pa_channel_position_to_string(position_mapping[pos]) << ',';
    });

    ss << pa_channel_position_to_string(position_mapping[mapping[channels - 1]]);

    ss << " sink_properties=device.description="sv << name;
    auto result = ss.str();

    BOOST_LOG(debug) << "null-sink args: "sv << result;
    return result;
  }

  // How long the sound server may take to answer a request, and to accept a
  // connection or a recording. The end of a stream waits for these, and Hermes
  // takes a stream that needs 10 s to end for hung and ends itself.
  constexpr auto answer_limit = 2s;
  constexpr auto open_limit = 4s;

  // How long a sink of the host may stay away after the sound server restarted.
  constexpr auto sinks_back_limit = 10s;

  /// A recording like pa_simple's, which has no time limit: a sound server that
  /// hangs would keep the thread that reads from it for good.
  struct mic_attr_t: public mic_t {
    util::safe_ptr<pa_mainloop, pa_mainloop_free> loop;
    util::safe_ptr<pa_context, pa_context_unref> ctx;
    util::safe_ptr<pa_stream, pa_stream_unref> stream;
    /// The part of the current fragment that was not read yet.
    const std::uint8_t *fragment = nullptr;
    std::size_t fragment_left = 0;
    /// What sample() returns once the recording is lost.
    capture_e lost = capture_e::error;

    ~mic_attr_t() override {
      if (ctx) {
        pa_context_disconnect(ctx.get());
      }
    }

    /// Handle what the server sent, or wait for that. False once the time is up.
    bool wait_until(std::chrono::steady_clock::time_point deadline) {
      const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
      return left > 0 && pa_mainloop_prepare(loop.get(), static_cast<int>(left)) >= 0 && pa_mainloop_poll(loop.get()) >= 0 && pa_mainloop_dispatch(loop.get()) >= 0;
    }

    /// @return 0, or a PulseAudio error code.
    int open(const char *server, const char *source, const pa_sample_spec &ss, const pa_channel_map &map, const pa_buffer_attr &attr) {
      const auto deadline = std::chrono::steady_clock::now() + open_limit;
      if (!*source) {
        return PA_ERR_INVALID;
      }
      loop.reset(pa_mainloop_new());
      if (!loop) {
        return PA_ERR_INTERNAL;
      }
      ctx.reset(pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine"));
      if (!ctx) {
        return PA_ERR_INTERNAL;
      }
      if (pa_context_connect(ctx.get(), server, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        return pa_context_errno(ctx.get());
      }
      for (auto state = pa_context_get_state(ctx.get()); state != PA_CONTEXT_READY; state = pa_context_get_state(ctx.get())) {
        if (!PA_CONTEXT_IS_GOOD(state)) {
          return pa_context_errno(ctx.get());
        }
        if (!wait_until(deadline)) {
          return PA_ERR_TIMEOUT;
        }
      }

      stream.reset(pa_stream_new(ctx.get(), "sunshine-record", &ss, &map));
      if (!stream || pa_stream_connect_record(stream.get(), source, &attr, PA_STREAM_ADJUST_LATENCY) < 0) {
        return pa_context_errno(ctx.get());
      }
      for (auto state = pa_stream_get_state(stream.get()); state != PA_STREAM_READY; state = pa_stream_get_state(stream.get())) {
        if (!PA_STREAM_IS_GOOD(state)) {
          return pa_context_errno(ctx.get());
        }
        if (!wait_until(deadline)) {
          return PA_ERR_TIMEOUT;
        }
      }
      return 0;
    }

    capture_e sample(std::vector<float> &sample_buf) override {
      // Only a server that hangs sends nothing for this long.
      const auto deadline = std::chrono::steady_clock::now() + 1s;
      auto buf = reinterpret_cast<std::uint8_t *>(sample_buf.data());
      auto wanted = sample_buf.size() * sizeof(float);
      while (wanted) {
        if (!fragment_left) {
          const void *data;
          if (pa_stream_peek(stream.get(), &data, &fragment_left) < 0) {
            BOOST_LOG(error) << "Couldn't read from the sound server: "sv << pa_strerror(pa_context_errno(ctx.get()));
            return lost;
          }
          if (!fragment_left) {
            if (!wait_until(deadline)) {
              return capture_e::timeout;
            }
            continue;
          }
          if (!data) {
            // A hole in the recording.
            pa_stream_drop(stream.get());
            fragment_left = 0;
            continue;
          }
          fragment = static_cast<const std::uint8_t *>(data);
        }

        const auto size = std::min(wanted, fragment_left);
        buf = std::copy_n(fragment, size, buf);
        fragment += size;
        wanted -= size;
        fragment_left -= size;
        if (!fragment_left) {
          pa_stream_drop(stream.get());
        }
      }

      return capture_e::ok;
    }
  };

  std::unique_ptr<mic_t> microphone([[maybe_unused]] const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, std::string source_name, const char *server = nullptr, capture_e lost = capture_e::error) {
    // Capture in the canonical layout, never in the order the Opus mapping
    // describes: the multistream encoder applies that mapping and the client
    // undoes it, so the two cancel. Handing it to PulseAudio as well made
    // PulseAudio reorder the samples a second time, which nothing undoes. The
    // built-in mappings are identities, so only a client's own surround-params
    // (webOS Moonlight sends 0,1,4,5,2,3) came out permuted.
    if (channels < 1 || channels > static_cast<int>(std::size(position_mapping))) {
      BOOST_LOG(error) << "Unsupported audio channel count: "sv << channels;
      return nullptr;
    }

    auto mic = std::make_unique<mic_attr_t>();
    mic->lost = lost;

    pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate, (std::uint8_t) channels};
    pa_channel_map pa_map;
    pa_channel_map_init(&pa_map);

    pa_map.channels = channels;
    std::copy_n(std::begin(position_mapping), channels, pa_map.map);

    pa_buffer_attr pa_attr = {
      .maxlength = uint32_t(-1),
      .tlength = uint32_t(-1),
      .prebuf = uint32_t(-1),
      .minreq = uint32_t(-1),
      .fragsize = uint32_t(frame_size * channels * sizeof(float))
    };

    if (const int status = mic->open(server, source_name.c_str(), ss, pa_map, pa_attr)) {
      BOOST_LOG(error) << "Couldn't record from the sound server: "sv << pa_strerror(status);
      return nullptr;
    }

    return mic;
  }

  std::unique_ptr<mic_t> session_audio::microphone(const std::string &pulse_server, const std::string &sink, const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size) {
    return ::platf::microphone(mapping, channels, sample_rate, frame_size, sink + ".monitor", pulse_server.c_str());
  }

  namespace pa {
    template<bool B, class T>
    struct add_const_helper;

    template<class T>
    struct add_const_helper<true, T> {
      using type = const std::remove_pointer_t<T> *;
    };

    template<class T>
    struct add_const_helper<false, T> {
      using type = const T *;
    };

    template<class T>
    using add_const_t = typename add_const_helper<std::is_pointer_v<T>, T>::type;

    template<class T>
    void pa_free(T *p) {
      pa_xfree(p);
    }

    using ctx_t = util::safe_ptr<pa_context, pa_context_unref>;
    using loop_t = util::safe_ptr<pa_threaded_mainloop, pa_threaded_mainloop_free>;
    using string_t = util::safe_ptr<char, pa_free<char>>;

    template<class T>
    using cb_simple_t = std::function<void(ctx_t::pointer, add_const_t<T> i)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, void *userdata) {
      auto &f = *(cb_simple_t<T> *) userdata;

      // Cannot similarly filter on eol here. Unless reported otherwise assume
      // we have no need for special filtering like cb?
      f(ctx, i);
    }

    template<class T>
    using cb_t = std::function<void(ctx_t::pointer, add_const_t<T> i, int eol)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, int eol, void *userdata) {
      auto &f = *(cb_t<T> *) userdata;

      // For some reason, pulseaudio calls this callback after disconnecting
      if (i && eol) {
        return;
      }

      f(ctx, i, eol);
    }

    void cb_i(ctx_t::pointer ctx, std::uint32_t i, void *userdata) {
      auto alarm = (safe::alarm_raw_t<int> *) userdata;

      alarm->ring(i);
    }

    void ctx_state_cb(ctx_t::pointer ctx, void *userdata) {
      auto &f = *(std::function<void(ctx_t::pointer)> *) userdata;

      f(ctx);
    }

    void success_cb(ctx_t::pointer ctx, int status, void *userdata) {
      assert(userdata != nullptr);

      auto alarm = (safe::alarm_raw_t<int> *) userdata;
      alarm->ring(status ? 0 : 1);
    }

    void cancel_cb(pa_operation *op, void *userdata) {
      // The alarm may be gone once the operation is done.
      if (pa_operation_get_state(op) == PA_OPERATION_CANCELLED) {
        ((safe::alarm_raw_t<int> *) userdata)->ring(-1);
      }
    }

    class server_t: public audio_control_t {
      enum ctx_event_e : int {
        ready,
        terminated,
        failed
      };

    public:
      loop_t loop;
      ctx_t ctx;
      std::string requested_sink;

      /// The default sink recorded last, before the sound server restarted.
      std::string default_sink;

      /// Held by whoever may have to connect again. Everything else reaches
      /// ctx through issue(), under the loop's lock.
      std::mutex reconnect_mutex;
      bool reconnected = false;

      /// When a recording first found the restarted server with a default sink.
      std::optional<std::chrono::steady_clock::time_point> default_back;

      struct {
        std::uint32_t stereo = PA_INVALID_INDEX;
        std::uint32_t surround51 = PA_INVALID_INDEX;
        std::uint32_t surround71 = PA_INVALID_INDEX;
      } index;

      std::unique_ptr<safe::event_t<ctx_event_e>> events;
      std::unique_ptr<std::function<void(ctx_t::pointer)>> events_cb;

      bool running = false;

      /**
       * PulseAudio calls are not thread-safe. The threaded main loop runs on a
       * thread of its own and dispatches every callback there with its lock
       * held; any other thread must hold that lock to call into the context.
       */
      class lock_t {
      public:
        explicit lock_t(pa_threaded_mainloop *loop):
            loop {loop} {
          pa_threaded_mainloop_lock(loop);
        }

        ~lock_t() {
          pa_threaded_mainloop_unlock(loop);
        }

        lock_t(const lock_t &) = delete;
        lock_t &operator=(const lock_t &) = delete;

      private:
        pa_threaded_mainloop *loop;
      };

      /**
       * Start an operation under the lock and let go of it there. The
       * operation still completes, and its callback rings the caller's alarm,
       * which the caller waits on without the lock. A lost connection cancels
       * the operation without its callback, so that rings the alarm here.
       * @return Whether the operation started.
       */
      template<class Make>
      bool issue(const safe::alarm_t<int> &alarm, Make make) {
        lock_t lock {loop.get()};
        pa_operation *op = make();
        if (!op) {
          return false;
        }
        pa_operation_set_state_callback(op, cancel_cb, alarm.get());
        pa_operation_unref(op);
        return true;
      }

      /**
       * Wait for the answer to an operation that issue() started. A server that
       * does not give it in time hangs: disconnecting cancels the operation and
       * makes the next ones fail at once, rather than wait as well, until
       * reconnect().
       */
      int answer(const safe::alarm_t<int> &alarm) {
        if (!alarm->wait_for(answer_limit)) {
          lock_t lock {loop.get()};
          // Still pending under the lock, so it belongs to this connection.
          if (!alarm->wait_for(0s)) {
            BOOST_LOG(warning) << "The sound server does not answer"sv;
            pa_context_disconnect(ctx.get());
          }
        }
        alarm->wait();
        return *alarm->status();
      }

      int context_errno() {
        lock_t lock {loop.get()};
        return pa_context_errno(ctx.get());
      }

      int init() {
        events = std::make_unique<safe::event_t<ctx_event_e>>();
        loop.reset(pa_threaded_mainloop_new());

        events_cb = std::make_unique<std::function<void(ctx_t::pointer)>>([this](ctx_t::pointer ctx) {
          switch (pa_context_get_state(ctx)) {
            case PA_CONTEXT_READY:
              events->raise(ready);
              break;
            case PA_CONTEXT_TERMINATED:
              BOOST_LOG(debug) << "Pulseadio context terminated"sv;
              events->raise(terminated);
              break;
            case PA_CONTEXT_FAILED:
              BOOST_LOG(debug) << "Pulseadio context failed"sv;
              events->raise(failed);
              break;
            case PA_CONTEXT_CONNECTING:
              BOOST_LOG(debug) << "Connecting to pulseaudio"sv;
            case PA_CONTEXT_UNCONNECTED:
            case PA_CONTEXT_AUTHORIZING:
            case PA_CONTEXT_SETTING_NAME:
              break;
          }
        });

        if (connect()) {
          return -1;
        }

        if (pa_threaded_mainloop_start(loop.get()) < 0) {
          BOOST_LOG(error) << "Couldn't run pulseaudio main loop"sv;
          return -1;
        }
        running = true;

        // Left in place for the destructor, which waits for the end.
        if (events->view(open_limit) != ready) {
          BOOST_LOG(error) << "Couldn't connect to the sound server"sv;
          return -1;
        }

        return 0;
      }

      /// Start connecting; events tells how it went.
      int connect() {
        lock_t lock {loop.get()};
        events->reset();
        ctx.reset(pa_context_new(pa_threaded_mainloop_get_api(loop.get()), "sunshine"));
        pa_context_set_state_callback(ctx.get(), ctx_state_cb, events_cb.get());

        auto status = pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        if (status) {
          BOOST_LOG(error) << "Couldn't connect to pulseaudio: "sv << pa_strerror(status);
          return -1;
        }

        return 0;
      }

      /**
       * @brief Connect again if the sound server restarted, and put back the
       *        sinks and the default sink that went with it.
       * @return Whether the connection is usable. If not, the next call starts over.
       */
      bool reconnect(const std::string &sink) {
        {
          lock_t lock {loop.get()};
          if (pa_context_get_state(ctx.get()) == PA_CONTEXT_READY) {
            return true;
          }
        }

        BOOST_LOG(info) << "Connecting to the sound server again"sv;
        reconnected = true;
        default_back.reset();
        index = {};
        // Bounded, as the end of a session waits for this.
        if (!connect() && events->view(answer_limit) == ready && sink_info() && (sink.empty() || !set_default_sink(sink))) {
          return true;
        }

        lock_t lock {loop.get()};
        pa_context_disconnect(ctx.get());
        return false;
      }

      int load_null(const char *name, const std::uint8_t *channel_mapping, int channels) {
        auto alarm = safe::make_alarm<int>();

        const bool op = issue(alarm, [&] {
          return pa_context_load_module(ctx.get(), "module-null-sink", to_string(name, channel_mapping, channels).c_str(), cb_i, alarm.get());
        });
        if (!op) {
          BOOST_LOG(error) << "Couldn't create load-module operation: "sv << pa_strerror(context_errno());
          return static_cast<int>(PA_INVALID_INDEX);
        }

        return answer(alarm);
      }

      int unload_null(std::uint32_t i) {
        if (i == PA_INVALID_INDEX) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        const bool op = issue(alarm, [&] {
          return pa_context_unload_module(ctx.get(), i, success_cb, alarm.get());
        });
        if (!op) {
          BOOST_LOG(error) << "Couldn't create unload-module operation: "sv << pa_strerror(context_errno());
          return -1;
        }

        if (answer(alarm)) {
          BOOST_LOG(error) << "Couldn't unload null-sink with index ["sv << i << "]: "sv << pa_strerror(context_errno());
          return -1;
        }

        return 0;
      }

      /**
       * @brief The module index behind a sink, or PA_INVALID_INDEX for none.
       *
       * Sinks are removed by module, not by name, and a session sink's module
       * index is not known here - it may have been loaded by an earlier run of
       * Hermes that a client is now reconnecting to. Looking it up keeps
       * removal honest across a restart.
       */
      std::uint32_t find_sink_module(const std::string &name) {
        auto alarm = safe::make_alarm<int>();
        std::uint32_t module_index = PA_INVALID_INDEX;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
              return;
            }
            alarm->ring(0);
            return;
          }

          if (sink_info->name && name == sink_info->name) {
            module_index = sink_info->owner_module;
          }
        };

        const bool op = issue(alarm, [&] {
          return pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f);
        });
        if (!op) {
          BOOST_LOG(error) << "Couldn't create sink info operation: "sv << pa_strerror(context_errno());
          return PA_INVALID_INDEX;
        }

        return answer(alarm) ? PA_INVALID_INDEX : module_index;
      }

      /**
       * @brief Whether a sink of this name is present right now.
       *
       * Asked separately from find_sink_module() because presence and
       * ownership are not the same question: a sink that is there can still
       * report no owner module - PipeWire's PulseAudio server does that for
       * the devices it did not load itself - so a module index is the wrong
       * thing to read an answer out of.
       */
      bool sink_exists(const std::string &name) {
        auto alarm = safe::make_alarm<int>();
        bool found = false;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
              return;
            }
            alarm->ring(0);
            return;
          }

          if (sink_info->name && name == sink_info->name) {
            found = true;
          }
        };

        const bool op = issue(alarm, [&] {
          return pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f);
        });
        if (!op) {
          BOOST_LOG(error) << "Couldn't create sink info operation: "sv << pa_strerror(context_errno());
          return false;
        }

        return answer(alarm) ? false : found;
      }

      bool create_session_sink(const std::string &name, const std::uint8_t *mapping, int channels) override {
        std::lock_guard lock {reconnect_mutex};
        if (!reconnect(requested_sink)) {
          return false;
        }

        // One that is already there counts as created. A client reconnecting to
        // a session whose sink outlived it should be given that sink back
        // rather than a second one under a name that is already taken.
        if (find_sink_module(name) != PA_INVALID_INDEX) {
          BOOST_LOG(debug) << "Reusing existing session sink ["sv << name << ']';
          return true;
        }

        const auto module = static_cast<std::uint32_t>(load_null(name.c_str(), mapping, channels));
        if (module == PA_INVALID_INDEX) {
          BOOST_LOG(warning) << "Couldn't create session sink ["sv << name << "]: "sv
                             << pa_strerror(context_errno());
          return false;
        }

        BOOST_LOG(info) << "Created session sink ["sv << name << "] with "sv << channels << " channel(s)"sv;
        return true;
      }

      void remove_session_sink(const std::string &name) override {
        std::lock_guard lock {reconnect_mutex};
        if (!reconnect(requested_sink)) {
          return;
        }

        const auto module = find_sink_module(name);
        if (module == PA_INVALID_INDEX) {
          return;
        }
        if (unload_null(module) == 0) {
          BOOST_LOG(debug) << "Removed session sink ["sv << name << ']';
        }
      }

      std::optional<sink_t> sink_info() override {
        constexpr auto stereo = "sink-sunshine-stereo";
        constexpr auto surround51 = "sink-sunshine-surround51";
        constexpr auto surround71 = "sink-sunshine-surround71";

        auto alarm = safe::make_alarm<int>();

        sink_t sink;

        // Count of all virtual sinks that are created by us
        int nullcount = 0;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));

              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          // Ensure Sunshine won't create a sink that already exists.
          if (!std::strcmp(sink_info->name, stereo)) {
            index.stereo = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround51)) {
            index.surround51 = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround71)) {
            index.surround71 = sink_info->owner_module;

            ++nullcount;
          }
        };

        const bool op = issue(alarm, [&] {
          return pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f);
        });

        if (!op) {
          BOOST_LOG(error) << "Couldn't create card info operation: "sv << pa_strerror(context_errno());

          return std::nullopt;
        }

        if (answer(alarm)) {
          return std::nullopt;
        }

        auto sink_name = get_default_sink_name();
        sink.host = sink_name;

        if (index.stereo == PA_INVALID_INDEX) {
          index.stereo = load_null(stereo, speaker::map_stereo, sizeof(speaker::map_stereo));
          if (index.stereo == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for stereo: "sv << pa_strerror(context_errno());
          } else {
            ++nullcount;
          }
        }

        if (index.surround51 == PA_INVALID_INDEX) {
          index.surround51 = load_null(surround51, speaker::map_surround51, sizeof(speaker::map_surround51));
          if (index.surround51 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-51: "sv << pa_strerror(context_errno());
          } else {
            ++nullcount;
          }
        }

        if (index.surround71 == PA_INVALID_INDEX) {
          index.surround71 = load_null(surround71, speaker::map_surround71, sizeof(speaker::map_surround71));
          if (index.surround71 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-71: "sv << pa_strerror(context_errno());
          } else {
            ++nullcount;
          }
        }

        if (sink_name.empty()) {
          BOOST_LOG(warning) << "Couldn't find an active default sink. Continuing with virtual audio only."sv;
        }

        if (nullcount == 3) {
          sink.null = std::make_optional(sink_t::null_t {stereo, surround51, surround71});
        }

        return std::make_optional(std::move(sink));
      }

      std::string get_default_sink_name() {
        std::string sink_name;
        auto alarm = safe::make_alarm<int>();

        cb_simple_t<pa_server_info *> server_f = [&](ctx_t::pointer ctx, const pa_server_info *server_info) {
          if (!server_info) {
            BOOST_LOG(error) << "Couldn't get pulseaudio server info: "sv << pa_strerror(pa_context_errno(ctx));
            alarm->ring(-1);
            return;
          }

          if (server_info->default_sink_name) {
            sink_name = server_info->default_sink_name;
          }
          alarm->ring(0);
        };

        const bool server_op = issue(alarm, [&] {
          return pa_context_get_server_info(ctx.get(), cb<pa_server_info *>, &server_f);
        });
        if (!server_op) {
          return sink_name;
        }
        answer(alarm);
        // No need to check status. If it failed just return default name.
        return sink_name;
      }

      std::string get_monitor_name(const std::string &sink_name) {
        std::string monitor_name;
        auto alarm = safe::make_alarm<int>();

        if (sink_name.empty()) {
          return monitor_name;
        }

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info for ["sv << sink_name
                               << "]: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          monitor_name = sink_info->monitor_source_name;
        };

        const bool sink_op = issue(alarm, [&] {
          return pa_context_get_sink_info_by_name(ctx.get(), sink_name.c_str(), cb<pa_sink_info *>, &sink_f);
        });
        if (!sink_op) {
          return monitor_name;
        }

        answer(alarm);
        // No need to check status. If it failed just return default name.
        BOOST_LOG(info) << "Found default monitor by name: "sv << monitor_name;
        return monitor_name;
      }

      std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size) override {
        std::lock_guard lock {reconnect_mutex};
        if (!reconnect(requested_sink)) {
          return nullptr;
        }

        // PipeWire names no default until its session manager is back. Opening a
        // recording before that only fails after open_limit and holds up the end
        // of the session.
        if (reconnected && get_default_sink_name() == "@DEFAULT_SINK@"sv) {
          return nullptr;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!default_back) {
          default_back = now;
        }

        // Sink choice priority:
        // 1. Config sink
        // 2. Last sink swapped to (Usually virtual in this case)
        // 3. Default Sink
        // An attempt was made to always use default to match the switching mechanic,
        // but this happens right after the swap so the default returned by PA was not
        // the new one just set!
        auto sink_name = config::audio.sink;
        if (sink_name.empty()) {
          sink_name = requested_sink;
        }
        if (sink_name.empty()) {
          // A restarted server may name another default until all sinks are back.
          // One that stays away, like an unplugged headset, is not waited for.
          if (!reconnected || default_sink.empty() || now - *default_back >= sinks_back_limit) {
            default_sink = get_default_sink_name();
          }
          sink_name = default_sink;
        }

        const auto monitor = get_monitor_name(sink_name);
        if (monitor.empty()) {
          BOOST_LOG(warning) << "The sound server has no sink ["sv << sink_name << "] to record"sv;
          return nullptr;
        }
        return ::platf::microphone(mapping, channels, sample_rate, frame_size, monitor, nullptr, capture_e::reinit);
      }

      std::unique_ptr<mic_t> microphone_from(const std::string &sink, const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size) override {
        // None of the priority above applies: the caller named the sink, and
        // the configured sink, the last swap and the default are all the wrong
        // answer for a session that owns one of its own.
        return ::platf::microphone(mapping, channels, sample_rate, frame_size, get_monitor_name(sink));
      }

      bool is_sink_available(const std::string &sink) override {
        // A monitor's audio device leaves with the monitor: disable the output
        // and the sound server drops the sink, then builds a new one under the
        // same name once the output is back. Callers use this to wait out that
        // gap, so answering "yes" unconditionally is the one answer that makes
        // the wait pointless.
        return !sink.empty() && sink_exists(sink);
      }

      std::vector<std::string> streams_playing_elsewhere(const std::string &sink) override {
        std::vector<std::string> elsewhere;
        if (sink.empty()) {
          return elsewhere;
        }

        std::string recorded_default;
        {
          // Asked every few seconds of a stream, so the connection is back soon
          // after the server hung, and the end of the stream finds it in place.
          std::lock_guard lock {reconnect_mutex};
          if (!reconnect(requested_sink)) {
            return elsewhere;
          }
          // Another one than sink if that did not come back.
          recorded_default = default_sink;
        }

        std::map<std::uint32_t, std::string> sink_names;
        {
          auto alarm = safe::make_alarm<int>();
          cb_t<pa_sink_info *> f = [&](ctx_t::pointer, const pa_sink_info *info, int) {
            if (!info) {
              alarm->ring(0);
              return;
            }
            sink_names.emplace(info->index, info->name ? info->name : "");
          };
          const bool op = issue(alarm, [&] {
            return pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f);
          });
          if (!op) {
            return elsewhere;
          }
          answer(alarm);
        }

        auto alarm = safe::make_alarm<int>();
        cb_t<pa_sink_input_info *> f = [&](ctx_t::pointer, const pa_sink_input_info *info, int) {
          if (!info) {
            alarm->ring(0);
            return;
          }
          const auto target = sink_names.find(info->sink);
          if (info->corked || target == sink_names.end() || target->second == sink || target->second == recorded_default) {
            return;
          }
          const char *application = pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_NAME);
          elsewhere.push_back(std::string {application ? application : (info->name ? info->name : "?")} + " -> " + target->second);
        };
        const bool op = issue(alarm, [&] {
          return pa_context_get_sink_input_info_list(ctx.get(), cb<pa_sink_input_info *>, &f);
        });
        if (!op) {
          return elsewhere;
        }
        answer(alarm);
        return elsewhere;
      }

      int set_sink(const std::string &sink) override {
        std::lock_guard lock {reconnect_mutex};
        if (!reconnect({}) || set_default_sink(sink)) {
          return -1;
        }

        requested_sink = sink;

        return 0;
      }

      int set_default_sink(const std::string &sink) {
        auto alarm = safe::make_alarm<int>();

        BOOST_LOG(info) << "Setting default sink to: ["sv << sink << "]"sv;
        const bool op = issue(alarm, [&] {
          return pa_context_set_default_sink(ctx.get(), sink.c_str(), success_cb, alarm.get());
        });

        if (!op) {
          BOOST_LOG(error) << "Couldn't create set default-sink operation: "sv << pa_strerror(context_errno());
          return -1;
        }

        if (answer(alarm)) {
          BOOST_LOG(error) << "Couldn't set default-sink ["sv << sink << "]: "sv << pa_strerror(context_errno());

          return -1;
        }

        return 0;
      }

      ~server_t() override {
        unload_null(index.stereo);
        unload_null(index.surround51);
        unload_null(index.surround71);

        if (running) {
          {
            lock_t lock {loop.get()};
            pa_context_disconnect(ctx.get());
          }

          KITTY_WHILE_LOOP(auto event = events->pop(), event != terminated && event != failed, {
            event = events->pop();
          })

          // Stopped without the lock: it joins the loop's thread. The context
          // goes before the loop, as members are destroyed in reverse order.
          pa_threaded_mainloop_stop(loop.get());
        }
      }
    };
  }  // namespace pa

  std::unique_ptr<audio_control_t> audio_control() {
    auto audio = std::make_unique<pa::server_t>();

    if (audio->init()) {
      return nullptr;
    }

    return audio;
  }
}  // namespace platf
