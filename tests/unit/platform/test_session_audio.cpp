/**
 * @file test_session_audio.cpp
 * @brief Real private PipeWire graphs, independent of a GPU or desktop server.
 */
  #include <algorithm>
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <cmath>
  #include <csignal>
  #include <filesystem>
  #include <fstream>
  #include <future>
  #include <gtest/gtest.h>
  #include <map>
  #include <optional>
  #include <pulse/simple.h>
  #include <src/audio.h>
  #include <src/globals.h>
  #include <src/platform/linux/clipboard_process.h>
  #include <src/platform/linux/session_audio.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <sys/un.h>
  #include <thread>
  #include <unistd.h>
  #include <utility>

namespace {
  namespace fs = std::filesystem;
  namespace audio = platf::session_audio;
  using namespace std::chrono_literals;

  class SessionAudioLiveTest: public testing::Test {
  protected:
    void SetUp() override {
      if (!std::getenv("HERMES_TEST_REQUIRE_PRIVATE_AUDIO")) {
        GTEST_SKIP() << "Private audio integration runs in the isolated-session CI job";
      }
      for (const char *name : {"XDG_RUNTIME_DIR", "PULSE_SERVER", "PULSE_SINK", "PULSE_SOURCE", "PIPEWIRE_REMOTE", "PATH"}) {
        const auto *value = std::getenv(name);
        environment[name] = value ? std::optional<std::string> {value} : std::nullopt;
      }
      std::string pattern = (fs::temp_directory_path() / "hermes-audio-XXXXXX").string();
      const char *directory = mkdtemp(pattern.data());
      ASSERT_NE(directory, nullptr);
      root = directory;
      setenv("XDG_RUNTIME_DIR", root.c_str(), 1);
    }

    void TearDown() override {
      for (const auto &[name, value] : environment) {
        if (value) {
          setenv(name.c_str(), value->c_str(), 1);
        } else {
          unsetenv(name.c_str());
        }
      }
      if (!root.empty()) {
        fs::remove_all(root);
      }
    }

    fs::path directory(const char *name) {
      const auto path = root / name;
      fs::create_directories(path);
      chmod(path.c_str(), 0700);
      return path;
    }

    nlohmann::json query(const audio::server_t &server, const char *command, const char *kind = nullptr) {
      const auto address = server.pulse_server();
      const char *arguments[] = {"pactl", "--server", address.c_str(), "--format=json", command, kind, nullptr};
      platf::clipboard::pipe_t pipe("/usr/bin/pactl", arguments, false);
      EXPECT_NE(pipe.get(), nullptr);
      if (!pipe.get()) {
        return nullptr;
      }
      std::string text;
      char buffer[4096];
      while (const auto bytes = fread(buffer, 1, sizeof(buffer), pipe.get())) {
        text.append(buffer, bytes);
      }
      EXPECT_TRUE(pipe.finish()) << text;
      const auto result = nlohmann::json::parse(text, nullptr, false);
      EXPECT_FALSE(result.is_discarded()) << text;
      return result;
    }

    void record_silence(std::unique_ptr<audio::server_t> &server, const std::string &sink) {
      ASSERT_TRUE(server);
      auto capture = audio::microphone(server->pulse_server(), sink, platf::speaker::map_stereo, 2, 48000, 480);
      ASSERT_TRUE(capture);
      std::vector<float> samples(960);
      auto result = std::async(std::launch::async, [&]() {
        return capture->sample(samples);
      });
      // The fixture's job has a hard timeout too; a healthy null sink supplies
      // silence immediately and must not require host audio playback.
      const auto status = result.wait_for(3s);
      if (status != std::future_status::ready) {
        server.reset();  // Disconnect the reader before joining its worker.
      }
      EXPECT_EQ(status, std::future_status::ready);
      EXPECT_EQ(result.get(), platf::capture_e::ok);
      EXPECT_TRUE(std::ranges::all_of(samples, [](float value) {
        return value == 0.0f;
      }));
    }

    static std::string output_of(const char *program, const std::vector<const char *> &arguments) {
      std::vector<const char *> terminated {program};
      terminated.insert(terminated.end(), arguments.begin(), arguments.end());
      terminated.push_back(nullptr);
      platf::clipboard::pipe_t pipe(program, terminated.data(), false);
      if (!pipe.get()) {
        return {};
      }
      std::string text;
      char buffer[4096];
      while (const auto bytes = fread(buffer, 1, sizeof(buffer), pipe.get())) {
        text.append(buffer, bytes);
      }
      EXPECT_TRUE(pipe.finish()) << text;
      return text;
    }

    // A stand-in for the host's own server, with one microphone. It knows no
    // real device, so the test never touches the desktop's sound.
    std::unique_ptr<audio::server_t> start_host() {
      const auto path = directory("host");
      auto host = audio::start(path.string(), "sink-host", 2, "source-host");
      if (host) {
        setenv("XDG_RUNTIME_DIR", path.c_str(), 1);
        setenv("PIPEWIRE_REMOTE", host->pipewire_remote().c_str(), 1);
        // A real session manager would have to pick among several.
        output_of("/usr/bin/pactl", {"--server", host->pulse_server().c_str(), "load-module", "module-null-sink", "media.class=Audio/Source/Virtual", "sink_name=source-other", "channel_map=mono"});
      }
      return host;
    }

    void choose_input(const audio::server_t &server, const char *source) {
      output_of("/usr/bin/pactl", {"--server", server.pulse_server().c_str(), "set-default-source", source});
    }

    // What the user chose, which is not always the input in use.
    static std::string chosen_input() {
      const auto text = output_of("/usr/bin/pw-metadata", {"-n", "default", "0", "default.configured.audio.source"});
      const auto value = text.find("value:'");
      return value == std::string::npos ? "" : text.substr(value + 7, text.find('\'', value + 7) - value - 7);
    }

    // The session manager follows a choice a moment later.
    std::string input_becomes(const audio::server_t &server, const std::string &source) {
      std::string current;
      for (const auto deadline = std::chrono::steady_clock::now() + 3s; std::chrono::steady_clock::now() < deadline; std::this_thread::sleep_for(20ms)) {
        current = query(server, "info").value("default_source_name", "");
        if (current == source) {
          break;
        }
      }
      return current;
    }

    // The default sink has a moment without a name while others are removed.
    std::string output_becomes(const audio::server_t &server, const std::string &sink) {
      std::string current;
      for (const auto deadline = std::chrono::steady_clock::now() + 3s; std::chrono::steady_clock::now() < deadline; std::this_thread::sleep_for(20ms)) {
        current = query(server, "info").value("default_sink_name", "");
        if (current == sink) {
          break;
        }
      }
      return current;
    }

    // The control of the host's sound server that every shared stream uses.
    static std::unique_ptr<platf::audio_control_t> host_control(const audio::server_t &host) {
      setenv("PULSE_SERVER", host.pulse_server().c_str(), 1);
      return platf::audio_control();
    }

    static std::unique_ptr<platf::mic_t> record_host(platf::audio_control_t &control) {
      return control.microphone(platf::speaker::map_stereo, 2, 48000, 480);
    }

    // Reads up to 4 s for a loud sample. The last result is left in result.
    static bool hears_sound(platf::mic_t &capture, platf::capture_e &result) {
      std::vector<float> samples(960);
      for (int i = 0; i < 400; ++i) {
        result = capture.sample(samples);
        if (result != platf::capture_e::ok) {
          return false;
        }
        if (std::ranges::any_of(samples, [](float value) {
              return std::abs(value) > 0.1f;
            })) {
          return true;
        }
      }
      return false;
    }

    // Loud 1 kHz on the default sink while it lives.
    class tone_t {
    public:
      explicit tone_t(const audio::server_t &host) {
        constexpr pa_sample_spec format {.format = PA_SAMPLE_S16LE, .rate = 48000, .channels = 1};
        player.reset(pa_simple_new(host.pulse_server().c_str(), "game", PA_STREAM_PLAYBACK, nullptr, "sound", &format, nullptr, nullptr, nullptr));
        EXPECT_TRUE(player);
        playing = player != nullptr;
        thread = std::thread {[this] {
          std::array<std::int16_t, 960> samples;
          for (std::size_t i = 0; i < samples.size(); ++i) {
            samples[i] = i / 24 % 2 ? 8000 : -8000;
          }
          while (playing && pa_simple_write(player.get(), samples.data(), sizeof samples, nullptr) == 0) {}
        }};
      }

      ~tone_t() {
        playing = false;
        thread.join();
      }

    private:
      std::unique_ptr<pa_simple, decltype(&pa_simple_free)> player {nullptr, pa_simple_free};
      std::atomic_bool playing;
      std::thread thread;
    };

    static pid_t process_of(const audio::server_t &server) {
      sockaddr_un address {.sun_family = AF_UNIX};
      const auto remote = server.pipewire_remote();
      remote.copy(address.sun_path, sizeof address.sun_path - 1);
      const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      ucred peer {};
      socklen_t size = sizeof peer;
      EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address), 0);
      EXPECT_EQ(getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size), 0);
      close(fd);
      return peer.pid;
    }

    void stop_session_manager(const audio::server_t &server) {
      for (const auto &client : query(server, "list", "clients")) {
        const auto &props = client.at("properties");
        if (props.value("application.process.binary", "") == "wireplumber") {
          kill(std::stoi(props.at("application.process.id").get<std::string>()), SIGKILL);
        }
      }
      for (int i = 0; i < 100 && query(server, "info").at("default_sink_name") != "@DEFAULT_SINK@"; ++i) {
        std::this_thread::sleep_for(20ms);
      }
      ASSERT_EQ(query(server, "info").at("default_sink_name"), "@DEFAULT_SINK@");
    }

    std::vector<std::string> sinks(const audio::server_t &server) {
      std::vector<std::string> names;
      for (const auto &sink : query(server, "list", "sinks")) {
        names.push_back(sink.at("name"));
      }
      std::ranges::sort(names);
      return names;
    }

    fs::path root;
    std::map<std::string, std::optional<std::string>> environment;
  };

  TEST_F(SessionAudioLiveTest, ConcurrentGraphsKeepHostDefaultsAndDevicesSeparate) {
    auto host = audio::start(directory("host").string(), "sink-host-test", 2, "");
    ASSERT_TRUE(host);
    const auto before = query(*host, "info");
    ASSERT_TRUE(before.is_object());
    setenv("PULSE_SERVER", host->pulse_server().c_str(), 1);
    setenv("PULSE_SINK", "sink-host-test", 1);
    setenv("PULSE_SOURCE", "source-that-only-the-host-has", 1);
    setenv("PIPEWIRE_REMOTE", host->pipewire_remote().c_str(), 1);

    auto first = audio::start(directory("one").string(), "sink-session-one", 2, "source-session-one");
    auto second = audio::start(directory("two").string(), "sink-session-two", 6, "");
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    const auto first_sinks = query(*first, "list", "sinks");
    const auto second_sinks = query(*second, "list", "sinks");
    ASSERT_TRUE(first_sinks.is_array());
    ASSERT_TRUE(second_sinks.is_array());
    ASSERT_EQ(first_sinks.size(), 1);
    ASSERT_EQ(second_sinks.size(), 1);
    EXPECT_EQ(first_sinks.at(0).at("name"), "sink-session-one");
    EXPECT_EQ(second_sinks.at(0).at("name"), "sink-session-two");
    ASSERT_TRUE(second_sinks.at(0).contains("sample_specification")) << second_sinks.dump();
    EXPECT_NE(second_sinks.at(0).at("sample_specification").get<std::string>().find("6ch"), std::string::npos);
    const auto first_info = query(*first, "info");
    EXPECT_EQ(first_info.at("default_sink_name"), "sink-session-one");
    EXPECT_EQ(first_info.at("default_source_name"), "source-session-one");
    const auto sources = query(*first, "list", "sources");
    ASSERT_TRUE(sources.is_array());
    // WirePlumber 0.5.13 considers the sink monitor for default input too.
    // Check the ranking even on newer versions that skip monitors.
    std::map<std::string, int> priorities;
    for (const auto &source : sources) {
      const auto name = source.at("name").get<std::string>();
      const auto &props = source.at("properties");
      priorities[name] = std::stoi(props.value("priority.session", props.value("priority.driver", "0")));
    }
    ASSERT_EQ(priorities.size(), 2);
    EXPECT_GT(priorities.at("source-session-one"), priorities.at("sink-session-one.monitor"));
    first.reset();
    EXPECT_EQ(query(*second, "info").at("default_sink_name"), "sink-session-two");
    const auto after = query(*host, "info");
    EXPECT_EQ(after.at("default_sink_name"), before.at("default_sink_name"));
    EXPECT_EQ(after.at("default_source_name"), before.at("default_source_name"));
    EXPECT_EQ(query(*host, "list", "sinks").size(), 1);
  }

  TEST_F(SessionAudioLiveTest, CaptureCanDisconnectAndResumeWithoutRestartingTheServer) {
    auto server = audio::start(directory("resume").string(), "sink-session-resume", 2, "");
    ASSERT_TRUE(server);
    record_silence(server, "sink-session-resume");
    ASSERT_TRUE(server);
    record_silence(server, "sink-session-resume");
    ASSERT_TRUE(server);
    EXPECT_EQ(query(*server, "info").at("default_sink_name"), "sink-session-resume");
  }

  TEST_F(SessionAudioLiveTest, TeardownRemovesTheMicrophoneAndAllowsRestart) {
    const auto path = directory("restart");
    auto server = audio::start(path.string(), "sink-session-restart", 2, "source-session-restart");
    ASSERT_TRUE(server);
    EXPECT_TRUE(audio::open_mic("source-session-restart"));
    server.reset();
    EXPECT_FALSE(audio::open_mic("source-session-restart"));
    server = audio::start(path.string(), "sink-session-restart", 2, "source-session-restart");
    ASSERT_TRUE(server);
    EXPECT_EQ(query(*server, "info").at("default_source_name"), "source-session-restart");
  }

  TEST_F(SessionAudioLiveTest, ASessionManagerThatExitsDuringStartupIsRejected) {
    const auto fake_bin = directory("fake-bin");
    const auto wireplumber = fake_bin / "wireplumber";
    std::ofstream {wireplumber} << "#!/bin/sh\nexit 0\n";
    ASSERT_EQ(chmod(wireplumber.c_str(), 0700), 0);
    const auto *path = std::getenv("PATH");
    const auto search_path = fake_bin.string() + ':' + (path ? path : "/usr/bin:/bin");
    setenv("PATH", search_path.c_str(), 1);
    const auto session_path = directory("failed-manager");
    auto server = audio::start(session_path.string(), "sink-session-failed", 2, "source-session-failed");
    EXPECT_FALSE(server);
    EXPECT_FALSE(audio::open_mic("source-session-failed"));
  }

  const std::string client_mic {audio::host_mic_source};

  TEST_F(SessionAudioLiveTest, AHostProgramHearsTheClientWhileItsMicrophoneIsOpen) {
    auto host = start_host();
    ASSERT_TRUE(host);
    choose_input(*host, "source-host");
    ASSERT_EQ(input_becomes(*host, "source-host"), "source-host");

    // Already recording the default input when the stream starts.
    constexpr pa_sample_spec format {.format = PA_SAMPLE_S16LE, .rate = 48000, .channels = 1};
    constexpr pa_buffer_attr latency {.maxlength = UINT32_MAX, .tlength = UINT32_MAX, .prebuf = UINT32_MAX, .minreq = UINT32_MAX, .fragsize = 960};
    std::unique_ptr<pa_simple, decltype(&pa_simple_free)> recorder {
      pa_simple_new(host->pulse_server().c_str(), "game", PA_STREAM_RECORD, nullptr, "voice chat", &format, nullptr, &latency, nullptr),
      pa_simple_free
    };
    ASSERT_TRUE(recorder);
    const auto hears = [&](bool sound) {
      std::array<std::int16_t, 480> samples;
      int matching = 0;
      for (const auto deadline = std::chrono::steady_clock::now() + 4s; matching < 20 && std::chrono::steady_clock::now() < deadline;) {
        if (pa_simple_read(recorder.get(), samples.data(), sizeof samples, nullptr) < 0) {
          return false;
        }
        const bool heard = std::ranges::any_of(samples, [](int sample) {
          return std::abs(sample) > 1000;
        });
        matching = heard == sound ? matching + 1 : 0;
      }
      return matching == 20;
    };
    EXPECT_TRUE(hears(false));

    auto mic = audio::open_mic(client_mic);
    ASSERT_TRUE(mic);
    std::atomic_bool speaking {true};
    std::thread client {[&] {
      std::array<std::int16_t, 960> voice;
      for (std::size_t i = 0; i < voice.size(); ++i) {
        voice[i] = i / 24 % 2 ? 8000 : -8000;  // 1 kHz
      }
      for (auto next = std::chrono::steady_clock::now(); speaking; std::this_thread::sleep_until(next += 20ms)) {
        mic->write(voice.data(), voice.size());
      }
    }};
    EXPECT_TRUE(hears(true));
    speaking = false;
    client.join();
    mic.reset();

    EXPECT_EQ(input_becomes(*host, "source-host"), "source-host");
    EXPECT_TRUE(hears(false));
  }

  TEST_F(SessionAudioLiveTest, TheHostsChoiceOfInputComesBackAfterTheStream) {
    auto host = start_host();
    ASSERT_TRUE(host);
    for (const std::string choice : {"source-host", "source-other"}) {
      choose_input(*host, choice.c_str());
      ASSERT_EQ(input_becomes(*host, choice), choice);
      const auto chosen = chosen_input();
      auto mic = audio::open_mic(client_mic);
      ASSERT_TRUE(mic);
      EXPECT_EQ(input_becomes(*host, client_mic), client_mic);
      mic.reset();
      EXPECT_EQ(input_becomes(*host, choice), choice);
      EXPECT_EQ(chosen_input(), chosen);
    }

    // Picked by hand during the stream: it is not Hermes' to change any more.
    auto mic = audio::open_mic(client_mic);
    ASSERT_TRUE(mic);
    ASSERT_EQ(input_becomes(*host, client_mic), client_mic);
    choose_input(*host, "source-host");
    ASSERT_EQ(input_becomes(*host, "source-host"), "source-host");
    mic.reset();
    EXPECT_EQ(input_becomes(*host, "source-host"), "source-host");
    EXPECT_NE(chosen_input().find("source-host"), std::string::npos);
  }

  TEST_F(SessionAudioLiveTest, AHostWhoseInputWasNeverChosenHasNoChoiceAfterTheStream) {
    auto host = start_host();
    ASSERT_TRUE(host);
    ASSERT_EQ(chosen_input(), "");
    const auto before = query(*host, "info").value("default_source_name", "");
    auto mic = audio::open_mic(client_mic);
    ASSERT_TRUE(mic);
    EXPECT_EQ(input_becomes(*host, client_mic), client_mic);
    mic.reset();
    EXPECT_EQ(chosen_input(), "");
    EXPECT_EQ(input_becomes(*host, before), before);
  }

  TEST_F(SessionAudioLiveTest, SeveralClientsShareTheHostInEitherOrderOfLeaving) {
    auto host = start_host();
    ASSERT_TRUE(host);
    choose_input(*host, "source-other");
    ASSERT_EQ(input_becomes(*host, "source-other"), "source-other");
    for (const bool first_leaves_first : {true, false}) {
      auto first = audio::open_mic(client_mic);
      auto second = audio::open_mic(client_mic);
      ASSERT_TRUE(first);
      ASSERT_TRUE(second);
      EXPECT_EQ(input_becomes(*host, client_mic + "-2"), client_mic + "-2");
      (first_leaves_first ? first : second).reset();
      const auto left = first_leaves_first ? client_mic + "-2" : client_mic;
      EXPECT_EQ(input_becomes(*host, left), left);
      (first_leaves_first ? second : first).reset();
      EXPECT_EQ(input_becomes(*host, "source-other"), "source-other");
    }
  }

  TEST_F(SessionAudioLiveTest, ASharedStreamHearsTheHostAgainAfterItsServerRestarts) {
    const std::vector<std::string> shared {"sink-host", "sink-sunshine-stereo", "sink-sunshine-surround51", "sink-sunshine-surround71"};
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    const auto sink = control->sink_info();
    ASSERT_TRUE(sink && sink->null);
    EXPECT_EQ(sink->host, "sink-host");
    ASSERT_EQ(control->set_sink(sink->null->stereo), 0);
    auto capture = record_host(*control);
    ASSERT_TRUE(capture);
    platf::capture_e result;
    {
      const tone_t tone {*host};
      EXPECT_TRUE(hears_sound(*capture, result));
    }

    for (int restart = 0; restart < 2; ++restart) {
      host.reset();
      while (hears_sound(*capture, result)) {}
      EXPECT_EQ(result, platf::capture_e::reinit);
      capture.reset();
      EXPECT_FALSE(record_host(*control));

      host = start_host();
      ASSERT_TRUE(host);
      capture = record_host(*control);
      ASSERT_TRUE(capture);
      EXPECT_EQ(sinks(*host), shared);
      EXPECT_EQ(query(*host, "info").at("default_sink_name"), sink->null->stereo);
      const tone_t tone {*host};
      EXPECT_TRUE(hears_sound(*capture, result));
    }

    // The end of the stream leaves the host as it was.
    capture.reset();
    EXPECT_EQ(control->set_sink(sink->host), 0);
    control.reset();
    EXPECT_EQ(sinks(*host), std::vector<std::string> {"sink-host"});
    EXPECT_EQ(query(*host, "info").at("default_sink_name"), "sink-host");
  }

  TEST_F(SessionAudioLiveTest, AStreamThatEndsAfterTheServerRestartedPutsTheHostsSinkBack) {
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    const auto sink = control->sink_info();
    ASSERT_TRUE(sink && sink->null);
    ASSERT_EQ(control->set_sink(sink->null->stereo), 0);
    host.reset();
    host = start_host();
    ASSERT_TRUE(host);
    EXPECT_EQ(control->set_sink(sink->host), 0);
    control.reset();
    EXPECT_EQ(sinks(*host), std::vector<std::string> {"sink-host"});
    EXPECT_EQ(query(*host, "info").at("default_sink_name"), "sink-host");
  }

  TEST_F(SessionAudioLiveTest, ARestartKeepsRecordingTheSameSinkOfTheHost) {
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    ASSERT_TRUE(control->sink_info());
    ASSERT_TRUE(record_host(*control));

    // Back with another sink first, as while its devices are still starting.
    const auto path = fs::path {std::getenv("XDG_RUNTIME_DIR")}.string();
    host.reset();
    host = audio::start(path, "sink-other", 2, "source-host");
    ASSERT_TRUE(host);
    EXPECT_FALSE(record_host(*control));
    output_of("/usr/bin/pactl", {"--server", host->pulse_server().c_str(), "load-module", "module-null-sink", "sink_name=sink-host"});
    EXPECT_TRUE(record_host(*control));
  }

  TEST_F(SessionAudioLiveTest, ASinkThatStaysAwayAfterARestartIsNotWaitedForForever) {
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    ASSERT_TRUE(control->sink_info());
    ASSERT_TRUE(record_host(*control));

    const auto path = fs::path {std::getenv("XDG_RUNTIME_DIR")}.string();
    host.reset();
    host = audio::start(path, "sink-other", 2, "source-host");
    ASSERT_TRUE(host);
    std::unique_ptr<platf::mic_t> capture;
    const auto asked = std::chrono::steady_clock::now();
    while (!(capture = record_host(*control)) && std::chrono::steady_clock::now() - asked < 15s) {
      std::this_thread::sleep_for(500ms);
    }
    EXPECT_GT(std::chrono::steady_clock::now() - asked, 9s);
    ASSERT_TRUE(capture);
    const tone_t tone {*host};
    platf::capture_e result;
    EXPECT_TRUE(hears_sound(*capture, result));
    // The client hears it, so it is not reported as playing elsewhere.
    EXPECT_EQ(control->streams_playing_elsewhere("sink-host"), std::vector<std::string> {});
  }

  TEST_F(SessionAudioLiveTest, AStreamThatStartsWithoutAServerGetsSoundOnceItIsThere) {
    for (const bool display_change : {false, true}) {
      auto host = start_host();
      ASSERT_TRUE(host);
      setenv("PULSE_SERVER", host->pulse_server().c_str(), 1);
      host.reset();
      if (display_change) {
        ::audio::hold_host_sink();
      }

      auto packets = mail::man->queue<::audio::packet_t>(mail::audio_packets);
      auto session = std::make_shared<safe::mail_raw_t>();
      auto stream = std::async(std::launch::async, [&] {
        ::audio::capture(session, {.packetDuration = 5, .channels = 2, .mask = 0x3}, nullptr);
      });
      EXPECT_FALSE(packets->pop(1s));
      host = start_host();
      EXPECT_TRUE(packets->pop(8s)) << "display change: " << display_change;
      if (host) {
        EXPECT_EQ(output_becomes(*host, "sink-sunshine-stereo"), "sink-sunshine-stereo");
      }
      session->event<bool>(mail::shutdown)->raise(true);
      stream.get();
      ::audio::release_host_sink();
      if (host) {
        // The hold is released on a thread of its own.
        for (int i = 0; i < 100 && sinks(*host).size() > 1; ++i) {
          std::this_thread::sleep_for(20ms);
        }
        EXPECT_EQ(sinks(*host), std::vector<std::string> {"sink-host"});
        EXPECT_EQ(output_becomes(*host, "sink-host"), "sink-host");
      }
    }
  }

  TEST_F(SessionAudioLiveTest, AStreamThatStartsBeforeTheSessionManagerGetsSoundOnceItIsThere) {
    for (const bool held : {false, true}) {
      auto host = start_host();
      ASSERT_TRUE(host);
      setenv("PULSE_SERVER", host->pulse_server().c_str(), 1);
      stop_session_manager(*host);
      auto context = held ? ::audio::get_audio_ctx_ref() : ::audio::audio_ctx_ref_t {};

      auto packets = mail::man->queue<::audio::packet_t>(mail::audio_packets);
      auto session = std::make_shared<safe::mail_raw_t>();
      auto stream = std::async(std::launch::async, [&] {
        ::audio::capture(session, {.packetDuration = 5, .channels = 2, .mask = 0x3}, nullptr);
      });
      EXPECT_FALSE(packets->pop(1s));
      host.reset();
      host = start_host();
      EXPECT_TRUE(packets->pop(8s)) << "held: " << held;
      if (host) {
        EXPECT_EQ(output_becomes(*host, "sink-sunshine-stereo"), "sink-sunshine-stereo");
      }
      session->event<bool>(mail::shutdown)->raise(true);
      stream.get();
      if (host && !held) {
        EXPECT_EQ(output_becomes(*host, "sink-host"), "sink-host");
      }
    }
  }

  TEST_F(SessionAudioLiveTest, AMissingConfiguredSinkDoesNotMoveTheHostsSoundAtEveryTry) {
    auto host = start_host();
    ASSERT_TRUE(host);
    setenv("PULSE_SERVER", host->pulse_server().c_str(), 1);
    const auto virtual_sink = [&]() {
      for (const auto &sink : query(*host, "list", "sinks")) {
        if (sink.at("name") == "sink-sunshine-stereo") {
          return sink.at("index").get<int>();
        }
      }
      return -1;
    };

    const auto configured = std::exchange(config::audio.sink, "sink-late");
    auto packets = mail::man->queue<::audio::packet_t>(mail::audio_packets);
    auto session = std::make_shared<safe::mail_raw_t>();
    auto stream = std::async(std::launch::async, [&] {
      ::audio::capture(session, {.packetDuration = 5, .channels = 2, .mask = 0x3}, nullptr);
    });
    EXPECT_FALSE(packets->pop(1s));
    const auto before = virtual_sink();
    EXPECT_GE(before, 0);
    EXPECT_EQ(output_becomes(*host, "sink-sunshine-stereo"), "sink-sunshine-stereo");

    auto control = host_control(*host);
    EXPECT_TRUE(control && control->create_session_sink("sink-late", platf::speaker::map_stereo, 2));
    EXPECT_TRUE(packets->pop(8s));
    EXPECT_EQ(virtual_sink(), before);

    session->event<bool>(mail::shutdown)->raise(true);
    stream.get();
    config::audio.sink = configured;
    EXPECT_EQ(output_becomes(*host, "sink-host"), "sink-host");
  }

  TEST_F(SessionAudioLiveTest, ARestartWithoutASessionManagerDoesNotHoldUpTheStream) {
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    ASSERT_TRUE(control->sink_info());
    ASSERT_TRUE(record_host(*control));
    host.reset();
    host = start_host();
    ASSERT_TRUE(host);
    stop_session_manager(*host);
    const auto asked = std::chrono::steady_clock::now();
    EXPECT_FALSE(record_host(*control));
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 5s);
  }

  TEST_F(SessionAudioLiveTest, ARequestEndsWhenTheServerDiesBeforeItAnswers) {
    auto host = start_host();
    ASSERT_TRUE(host);
    std::shared_ptr<platf::audio_control_t> control = host_control(*host);
    ASSERT_TRUE(control);
    const auto server = process_of(*host);
    ASSERT_GT(server, 0);
    ASSERT_EQ(kill(server, SIGSTOP), 0);
    std::packaged_task<void()> request {[control] {
      control->streams_playing_elsewhere("sink-host");
    }};
    auto answered = request.get_future();
    std::thread asking {std::move(request)};
    EXPECT_EQ(answered.wait_for(200ms), std::future_status::timeout);
    kill(server, SIGKILL);
    if (answered.wait_for(3s) == std::future_status::ready) {
      asking.join();
    } else {
      asking.detach();
      FAIL() << "still waiting for a server that is gone";
    }
  }

  TEST_F(SessionAudioLiveTest, AStreamEndsInTimeWhenTheServerStopsAnswering) {
    // Hermes gives a session 10 s to end and then ends itself.
    constexpr auto limit = 8s;
    auto host = start_host();
    ASSERT_TRUE(host);
    setenv("PULSE_SERVER", host->pulse_server().c_str(), 1);
    const auto server = process_of(*host);
    ASSERT_GT(server, 0);
    auto packets = mail::man->queue<::audio::packet_t>(mail::audio_packets);

    for (const bool own_server : {false, true}) {
      ::audio::config_t config {.packetDuration = 5, .channels = 2, .mask = 0x3};
      if (own_server) {
        config.session_sink = "sink-host";
        config.session_server = host->pulse_server();
      }
      auto session = std::make_shared<safe::mail_raw_t>();
      auto stream = std::async(std::launch::async, [&] {
        ::audio::capture(session, config, nullptr);
      });
      const bool streaming = packets->pop(5s).has_value();
      EXPECT_TRUE(streaming);

      EXPECT_EQ(kill(server, SIGSTOP), 0);
      std::this_thread::sleep_for(500ms);
      session->event<bool>(mail::shutdown)->raise(true);
      EXPECT_EQ(stream.wait_for(limit), std::future_status::ready) << "own server: " << own_server;
      kill(server, SIGCONT);
      stream.get();
    }
  }

  TEST_F(SessionAudioLiveTest, AServerThatNeverAnswersIsGivenUpInTime) {
    // Accepts connections, which the kernel does on its own, and says nothing.
    const auto path = (root / "silent").string();
    sockaddr_un address {.sun_family = AF_UNIX};
    path.copy(address.sun_path, sizeof address.sun_path - 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_EQ(bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address), 0);
    ASSERT_EQ(listen(fd, 8), 0);
    setenv("PULSE_SERVER", ("unix:" + path).c_str(), 1);

    auto asked = std::chrono::steady_clock::now();
    EXPECT_FALSE(platf::audio_control());
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 6s);
    asked = std::chrono::steady_clock::now();
    EXPECT_FALSE(audio::microphone("unix:" + path, "sink-host", platf::speaker::map_stereo, 2, 48000, 480));
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 6s);

    // Several streams that start then end in time as well.
    std::vector<std::shared_ptr<safe::mail_raw_t>> sessions;
    std::vector<std::future<void>> streams;
    for (int i = 0; i < 3; ++i) {
      sessions.push_back(std::make_shared<safe::mail_raw_t>());
      streams.push_back(std::async(std::launch::async, [session = sessions.back()] {
        ::audio::capture(session, {.packetDuration = 5, .channels = 2, .mask = 0x3}, nullptr);
      }));
    }
    std::this_thread::sleep_for(200ms);
    asked = std::chrono::steady_clock::now();
    for (const auto &session : sessions) {
      session->event<bool>(mail::shutdown)->raise(true);
    }
    for (auto &stream : streams) {
      stream.get();
    }
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 6s);
    close(fd);
  }

  TEST_F(SessionAudioLiveTest, SoundAndTheHostsSinkComeBackWithAServerThatHung) {
    auto host = start_host();
    ASSERT_TRUE(host);
    auto control = host_control(*host);
    ASSERT_TRUE(control);
    const auto sink = control->sink_info();
    ASSERT_TRUE(sink && sink->null);
    ASSERT_EQ(control->set_sink(sink->null->stereo), 0);
    auto capture = record_host(*control);
    ASSERT_TRUE(capture);
    const auto server = process_of(*host);
    ASSERT_GT(server, 0);
    const tone_t tone {*host};
    platf::capture_e result;
    ASSERT_TRUE(hears_sound(*capture, result));

    ASSERT_EQ(kill(server, SIGSTOP), 0);
    const auto stopped = std::chrono::steady_clock::now();
    control->streams_playing_elsewhere("sink-host");
    EXPECT_LT(std::chrono::steady_clock::now() - stopped, 4s);
    kill(server, SIGCONT);

    // The recording goes on, and the next request connects again.
    std::vector<float> samples(960);
    for (const auto deadline = std::chrono::steady_clock::now() + 5s; capture->sample(samples) == platf::capture_e::timeout && std::chrono::steady_clock::now() < deadline;) {}
    EXPECT_TRUE(hears_sound(*capture, result));
    control->streams_playing_elsewhere("sink-host");
    EXPECT_TRUE(control->is_sink_available("sink-host"));
    EXPECT_TRUE(control->create_session_sink("sink-session", platf::speaker::map_stereo, 2));
    EXPECT_TRUE(control->is_sink_available("sink-session"));
    control->remove_session_sink("sink-session");
    capture.reset();
    EXPECT_EQ(control->set_sink(sink->host), 0);
    control.reset();
    EXPECT_EQ(sinks(*host), std::vector<std::string> {"sink-host"});
    EXPECT_EQ(query(*host, "info").at("default_sink_name"), "sink-host");
  }

  TEST_F(SessionAudioLiveTest, ASessionsOwnServerIsNotWaitedFor) {
    auto server = audio::start(directory("own").string(), "sink-session-own", 2, "");
    ASSERT_TRUE(server);
    auto capture = audio::microphone(server->pulse_server(), "sink-session-own", platf::speaker::map_stereo, 2, 48000, 480);
    ASSERT_TRUE(capture);
    server.reset();
    platf::capture_e result;
    EXPECT_FALSE(hears_sound(*capture, result));
    EXPECT_EQ(result, platf::capture_e::error);
  }

  TEST_F(SessionAudioLiveTest, AHostWithoutPipeWireOffersNoMicrophone) {
    EXPECT_FALSE(audio::host_mic_available());
    EXPECT_FALSE(audio::open_mic(client_mic));
    auto host = start_host();
    ASSERT_TRUE(host);
    EXPECT_TRUE(audio::host_mic_available());
  }
}  // namespace
