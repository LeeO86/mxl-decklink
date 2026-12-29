// SPDX-License-Identifier: MIT
// IS-05 master_enable of an MXL sender (an SDI input): only the writer of
// this one sender stops, the capture and the other flows go on. And /livez,
// which names a thread that stands still.
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <doctest/doctest.h>
#include <mxl/time.h>

#include "channel/channel_manager.hpp"
#include "config/videomodes.hpp"
#include "mxlbridge/audioreader.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/videoreader.hpp"
#include "ops/health.hpp"
#include "ops/httpserver.hpp"
#include "ops/metrics.hpp"
#include "util/heartbeat.hpp"
#include "util/v210.hpp"

using namespace mxldl;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace
{
    constexpr int kDeckChannels = 8;
    constexpr std::int32_t kStampModulo = 30000;

    /// What the test asks of the fake input, and what the input saw.
    struct Input
    {
        std::atomic<int> opens{0};
        std::atomic<std::uint64_t> frames{0}; // delivered
        std::atomic<std::int64_t> longestCallbackNs{0};
        std::atomic<bool> announceChange{false}; // report the mode again as a new one
        std::atomic<bool> hang{false}; // the card does not come back from an open or a mode change
        std::atomic<bool> hangInStop{false};
    };

    /// Delivers one frame per frame period with 960 samples whose value counts
    /// the frames, and an ANC packet.
    class FakeCapture final : public dl::ICaptureSession
    {
    public:
        explicit FakeCapture(Input& input)
            : _input(input)
        {}
        ~FakeCapture() override
        {
            stop();
        }
        std::optional<std::string> enable(Params const& params, dl::CaptureCallbacks callbacks) override
        {
            _params = params;
            _callbacks = std::move(callbacks);
            waitWhileHanging();
            return std::nullopt;
        }
        std::optional<std::string> start() override
        {
            _running = true;
            _thread = std::thread([this] { run(); });
            return std::nullopt;
        }
        void stop() override
        {
            while (_input.hangInStop)
            {
                std::this_thread::sleep_for(10ms);
            }
            _running = false;
            if (_thread.joinable())
            {
                _thread.join();
            }
        }
        void resetStreams() override {}
        std::optional<std::string> changeMode(config::VideoMode const&) override
        {
            waitWhileHanging();
            return std::nullopt;
        }
        void disable() override
        {
            stop();
        }
        bool signalLocked() override
        {
            return true;
        }
        std::optional<std::uint64_t> hardwareClockNowNs() override
        {
            return ::mxlGetTime();
        }

    private:
        void waitWhileHanging()
        {
            while (_input.hang)
            {
                std::this_thread::sleep_for(10ms);
            }
        }

        void run()
        {
            auto const& mode = _params.mode;
            mxlRational const rate{mode.rateNumerator, mode.rateDenominator};
            dl::VideoFrameView v;
            v.width = mode.width;
            v.height = mode.height;
            v.rowBytes = util::v210RowBytes(v.width);
            v.hasHardwareTimestamp = true;
            std::vector<std::uint8_t> const picture(v.rowBytes * v.height, 0x55);
            v.bytes = picture.data();
            util::AncPacket packet;
            packet.did = 0x61;
            packet.sdid = 0x02;
            packet.lineNumber = 9;
            packet.userData = {0x01, 0x02};
            v.ancPackets.push_back(packet);
            std::vector<std::int32_t> samples(960 * kDeckChannels);

            auto next = ::mxlGetCurrentIndex(&rate) + 1;
            std::int32_t stamp = 0;
            while (_running)
            {
                std::this_thread::sleep_for(std::chrono::nanoseconds(::mxlGetNsUntilIndex(next, &rate)));
                if (_input.announceChange.exchange(false))
                {
                    _callbacks.onFormatChanged({mode});
                }
                v.hardwareTimestampNs = ::mxlIndexToTimestamp(&rate, next) + 1'000'000; // the hardware clock is TAI here
                ++next;
                stamp = stamp % kStampModulo + 1;
                std::fill(samples.begin(), samples.end(), stamp << 16);
                dl::AudioPacketView const audio{samples.data(), 960};
                auto const before = std::chrono::steady_clock::now();
                _callbacks.onFrame(v, &audio);
                auto const took = std::chrono::nanoseconds(std::chrono::steady_clock::now() - before).count();
                _input.longestCallbackNs = std::max(_input.longestCallbackNs.load(), static_cast<std::int64_t>(took));
                ++_input.frames;
            }
        }

        Input& _input;
        Params _params;
        dl::CaptureCallbacks _callbacks;
        std::atomic<bool> _running{false};
        std::thread _thread;
    };

    class FakeCard final : public dl::ICard, public dl::ISubDevice
    {
    public:
        explicit FakeCard(Input& input)
            : _input(input)
        {
            _info.supportsCapture = true;
            _info.supportsInputFormatDetection = true;
        }
        std::string const& displayName() const override
        {
            return _name;
        }
        std::uint32_t persistentId() const override
        {
            return 1;
        }
        std::size_t subDeviceCount() const override
        {
            return 1;
        }
        dl::ISubDevice& subDevice(std::size_t) override
        {
            return *this;
        }
        std::optional<std::string> applyProfile(config::CardProfile) override
        {
            return std::nullopt;
        }
        void setCallbacks(dl::CardCallbacks) override {}
        dl::SubDeviceInfo const& info() const override
        {
            return _info;
        }
        bool supportsMode(config::VideoMode const&, config::Direction) override
        {
            return true;
        }
        dl::SubDeviceStatus status() override
        {
            return {};
        }
        std::unique_ptr<dl::ICaptureSession> openCapture() override
        {
            ++_input.opens;
            return std::make_unique<FakeCapture>(_input);
        }
        std::unique_ptr<dl::IPlaybackSession> openPlayback() override
        {
            return nullptr;
        }

    private:
        Input& _input;
        std::string const _name = "fake";
        dl::SubDeviceInfo _info;
    };

    template<typename F>
    bool within(std::chrono::milliseconds limit, F const& condition)
    {
        auto const end = std::chrono::steady_clock::now() + limit;
        while (!condition())
        {
            if (std::chrono::steady_clock::now() > end)
            {
                return false;
            }
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    /// One input channel with video, two audio flows and ANC in its own domain.
    struct Bench
    {
        fs::path path;
        Input input;
        FakeCard card{input};
        ops::Registry metrics;
        config::ChannelConfig ch;
        std::unique_ptr<mxlbridge::Domain> domain;
        std::unique_ptr<channel::ChannelManager> channels;

        explicit Bench(std::string const& mode)
        {
            std::error_code ec;
            path = (fs::is_directory("/dev/shm", ec) ? fs::path("/dev/shm") : fs::temp_directory_path()) / ("mxldl-senders-" + std::to_string(::getpid()));
            fs::remove_all(path);
            domain = std::make_unique<mxlbridge::Domain>(path.string());
            ch.label = "in";
            ch.groupHint = "senders";
            ch.videoModeName = mode;
            if (mode != "auto")
            {
                ch.videoMode = config::lookupVideoMode(mode);
            }
            ch.audioChannelCount = kDeckChannels;
            ch.videoFlowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e5f01");
            ch.audioFlows.resize(2);
            for (int i = 0; i < 2; ++i)
            {
                auto& af = ch.audioFlows[static_cast<std::size_t>(i)];
                af.index = i;
                af.flowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e5f1" + std::to_string(i));
                af.deckLinkChannels = {2 * i, 2 * i + 1};
            }
            ch.ancEnable = true;
            ch.ancFlowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e5f21");
            config::Config global;
            global.domainPath = path.string();
            global.channels = {ch};
            channels = std::make_unique<channel::ChannelManager>(global, card, *domain, metrics);
        }

        ~Bench()
        {
            channels.reset();
            domain.reset();
            std::error_code ec;
            fs::remove_all(path, ec);
        }

        void apply()
        {
            REQUIRE(std::holds_alternative<channel::ChannelManager::ApplyResult>(channels->applyChannels({ch})));
        }

        std::string senderGauge(std::string const& sender)
        {
            auto const text = metrics.render();
            auto const at = text.find("sender=\"" + sender + "\"");
            auto const value = text.find("} ", at);
            return at == std::string::npos ? "" : text.substr(value + 2, text.find('\n', value) - value - 2);
        }
        std::string video() const
        {
            return ch.videoFlowId.toString();
        }
        std::string audio(std::size_t i) const
        {
            return ch.audioFlows[i].flowId.toString();
        }
        bool onDisk(std::string const& id) const
        {
            return fs::exists(path / (id + ".mxl-flow"));
        }
        std::size_t flowsOnDisk() const
        {
            std::size_t n = 0;
            for (auto const& e : fs::directory_iterator(path))
            {
                n += e.path().extension() == ".mxl-flow" ? 1 : 0;
            }
            return n;
        }
        /// The flow is there and its newest grain is not older than 200 ms.
        bool written(std::string const& id)
        {
            try
            {
                mxlbridge::VideoReader const reader(*domain, id);
                auto const rate = reader.grainRate();
                auto const head = reader.headIndex();
                return head != 0 && ::mxlGetCurrentIndex(&rate) < head + 10;
            }
            catch (std::exception const&)
            {
                return false;
            }
        }
    };

    /// Reads a flow grain by grain (audio: block by block) and counts what is
    /// not there or does not follow on the one before.
    class Follower
    {
    public:
        Follower(Bench const& bench, std::string const& id, bool video)
            : _domain(bench.path.string())
        {
            if (video)
            {
                _thread = std::thread([this, id] {
                    mxlbridge::VideoReader reader(_domain, id);
                    mxlbridge::VideoReader::Grain grain;
                    for (auto index = reader.headIndex() + 1; !_stop; ++index)
                    {
                        bool const ok = reader.getGrain(index, 200'000'000, grain) == MXL_STATUS_OK && (grain.info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
                        note(ok);
                    }
                });
                return;
            }
            _thread = std::thread([this, id] {
                mxlbridge::AudioReader reader(_domain, id);
                std::vector<std::int32_t> block(960 * 2);
                std::vector<int> const map{0, 1};
                std::int32_t last = 0;
                for (auto end = reader.headIndex() + 960; !_stop; end += 960)
                {
                    bool const ok = reader.readSamples(end, 960, 200'000'000, block.data(), 2, map, config::AudioSampleType::Int32) == MXL_STATUS_OK;
                    auto const stamp = block[1000] >> 16;
                    note(ok && (last == 0 || stamp == last % kStampModulo + 1));
                    last = stamp;
                }
            });
        }

        std::pair<int, int> stop() // read, lost
        {
            _stop = true;
            _thread.join();
            return {_read, _lost};
        }

    private:
        void note(bool ok)
        {
            if (!_stop)
            {
                ++(ok ? _read : _lost);
            }
        }

        mxlbridge::Domain _domain;
        std::atomic<bool> _stop{false};
        int _read = 0;
        int _lost = 0;
        std::thread _thread;
    };
}

TEST_CASE("a sender goes off and on again without the capture and the other senders of the channel noticing")
{
    for (std::string const mode : {"HD1080p50", "4K2160p50"})
    {
        CAPTURE(mode);
        Bench bench(mode);
        bench.channels->startAll();
        REQUIRE(within(5s, [&] { return bench.written(bench.video()) && bench.flowsOnDisk() == 4; }));

        // Two readers hold the video flow open the whole time.
        mxlbridge::Domain first(bench.path.string());
        mxlbridge::Domain second(bench.path.string());
        mxlbridge::VideoReader const readerA(first, bench.video());
        mxlbridge::VideoReader const readerB(second, bench.video());

        // Video off and on: both audio flows and ANC go on.
        Follower audio0(bench, bench.audio(0), false);
        Follower audio1(bench, bench.audio(1), false);
        std::this_thread::sleep_for(200ms);
        for (int i = 0; i < 3; ++i)
        {
            bench.ch.videoMxlActive = false;
            bench.apply();
            bench.apply(); // the same again
            CHECK(within(1s, [&] { return !bench.onDisk(bench.video()); }));
            CHECK(bench.flowsOnDisk() == 3);
            CHECK(bench.senderGauge("video") == "0");
            CHECK(bench.senderGauge("audio0") == "1");
            bench.ch.videoMxlActive = true;
            bench.apply();
            CHECK(within(1s, [&] { return bench.written(bench.video()); })); // the same flow id
        }
        auto const [read0, lost0] = audio0.stop();
        auto const [read1, lost1] = audio1.stop();
        CHECK(read0 > 10);
        CHECK(lost0 == 0);
        CHECK(lost1 == 0);

        // One audio sender off and on: the video and the other audio go on.
        Follower video(bench, bench.video(), true);
        Follower other(bench, bench.audio(1), false);
        std::this_thread::sleep_for(200ms);
        for (int i = 0; i < 3; ++i)
        {
            bench.ch.audioFlows[0].mxlActive = false;
            bench.apply();
            CHECK(within(1s, [&] { return !bench.onDisk(bench.audio(0)); }));
            CHECK(bench.flowsOnDisk() == 3);
            bench.ch.audioFlows[0].mxlActive = true;
            bench.apply();
            CHECK(within(1s, [&] { return bench.onDisk(bench.audio(0)); }));
        }
        auto const [videoRead, videoLost] = video.stop();
        auto const [otherRead, otherLost] = other.stop();
        CHECK(videoRead > 10);
        CHECK(videoLost == 0);
        CHECK(otherLost == 0);

        // All off: the capture runs and its frames are counted.
        bench.ch.videoMxlActive = bench.ch.audioFlows[0].mxlActive = bench.ch.audioFlows[1].mxlActive = bench.ch.ancMxlActive = false;
        bench.apply();
        CHECK(within(1s, [&] { return bench.flowsOnDisk() == 0; }));
        auto const before = bench.channels->channels()[0].framesTotal;
        std::this_thread::sleep_for(300ms);
        auto const view = bench.channels->channels()[0];
        CHECK(view.framesTotal >= before + 10);
        CHECK(view.signalLocked);
        CHECK(view.flowsReady); // /readyz is not affected
        CHECK(view.state == channel::State::Healthy);
        CHECK(bench.input.opens == 1); // never restarted
        bench.channels->stopAll();
        CHECK(bench.channels->channels()[0].framesDropped == 0);
        MESSAGE(mode << ": longest capture callback " << bench.input.longestCallbackNs / 1'000'000.0 << " ms, lost grains of the other senders "
                     << lost0 + lost1 + videoLost + otherLost << " of " << read0 + read1 + videoRead + otherRead);
    }
}

TEST_CASE("a sender that is off at the start, and one that is switched off during a format change, stay off")
{
    Bench bench("auto");
    bench.ch.audioFlows[1].mxlActive = false;
    bench.apply(); // before the start
    bench.channels->startAll();
    REQUIRE(within(5s, [&] { return bench.written(bench.video()); }));
    CHECK(bench.flowsOnDisk() == 3);

    bench.input.announceChange = true;
    REQUIRE(within(2s, [&] { return bench.flowsOnDisk() == 0; }));
    bench.ch.videoMxlActive = false;
    bench.apply();
    REQUIRE(within(8s, [&] { return bench.flowsOnDisk() == 2; })); // new ids: audio 0 and ANC
    std::this_thread::sleep_for(300ms);
    CHECK(bench.flowsOnDisk() == 2);
    auto const newId = bench.channels->channels()[0].activeVideoFlowId;
    CHECK(newId != bench.video());
    bench.ch.videoMxlActive = true;
    bench.apply();
    CHECK(within(1s, [&] { return bench.written(newId); })); // the id of after the change
    CHECK(bench.input.opens == 1);
}

TEST_CASE("a sender that cannot be opened is tried again and does not hold up the others")
{
    Bench bench("HD720p50");
    bench.ch.videoMxlActive = false;
    bench.apply();
    bench.channels->startAll();
    REQUIRE(within(5s, [&] { return bench.flowsOnDisk() == 3; }));
    auto const inTheWay = bench.path / (bench.video() + ".mxl-flow");
    std::this_thread::sleep_for(200ms); // the audio has a head
    std::ofstream(inTheWay) << "a file where the flow directory belongs";
    Follower audio(bench, bench.audio(0), false);
    bench.ch.videoMxlActive = true;
    bench.apply();
    std::this_thread::sleep_for(500ms);
    CHECK_FALSE(bench.written(bench.video()));
    fs::remove(inTheWay);
    CHECK(within(3s, [&] { return bench.written(bench.video()); }));
    CHECK(audio.stop().second == 0);
    CHECK(bench.input.opens == 1);
}

TEST_CASE("/livez names a thread that did not move for 10 s, never a channel whose card is slow")
{
    Bench bench("auto");
    config::Config const cfg;
    ops::HealthService health(cfg, *bench.channels, bench.metrics);
    // A slow card: a start and a format change of 11 s each are normal work.
    bench.input.hang = true;
    bench.channels->startAll();
    std::this_thread::sleep_for(11s);
    CHECK(health.livez().status == 200);
    bench.input.hang = false;
    REQUIRE(within(5s, [&] { return bench.written(bench.video()); }));
    util::Heartbeat atRest("at rest");
    atRest.beat();
    atRest.rest();
    CHECK(util::Heartbeat::stalled(1s).empty());

    bench.input.hang = true;
    bench.input.announceChange = true;
    util::Heartbeat hung("a callback that hangs");
    std::this_thread::sleep_for(8s);
    hung.beat();
    std::this_thread::sleep_for(3s);
    CHECK(health.livez().status == 200);
    std::this_thread::sleep_for(8s);
    auto const answer = health.livez();
    CHECK(answer.status == 503);
    CHECK(answer.body == "stalled for 10 s: a callback that hangs\n");
    hung.rest();
    CHECK(health.livez().status == 200);
    bench.input.hang = false;
}

TEST_CASE("a supervisor that hangs in the card makes its channel degraded until it goes on")
{
    Bench bench("auto");
    bench.channels->startAll();
    REQUIRE(within(5s, [&] { return bench.written(bench.video()); }));
    auto const state = [&] {
        (void)bench.channels->housekeeping();
        return bench.channels->channels()[0].state;
    };
    CHECK(state() == channel::State::Healthy);
    auto const before = channel::SupervisorWatch::limit.exchange(2s);
    bench.input.hang = true;
    bench.input.announceChange = true;
    std::this_thread::sleep_for(2500ms);
    (void)state();
    for (int i = 0; i < 10; ++i)
    {
        std::this_thread::sleep_for(50ms); // frames still come
        CHECK(state() == channel::State::Degraded);
    }
    channel::SupervisorWatch::limit = before;
    bench.input.hang = false;
    CHECK(within(8s, [&] { return state() == channel::State::Healthy && bench.written(bench.channels->channels()[0].activeVideoFlowId); }));
}

TEST_CASE("/livez answers while a card stops slowly and /readyz waits for it")
{
    Bench bench("HD720p50");
    config::Config const cfg;
    ops::HealthService health(cfg, *bench.channels, bench.metrics);
    std::unique_ptr<ops::HttpServer> server;
    for (int port = 49300; port < 49400 && !server; ++port)
    {
        try
        {
            server = std::make_unique<ops::HttpServer>(
                port, [&](ops::HttpRequest const& r) { return r.path == "/livez" ? health.livez() : health.readyz(); }, "test-http");
            server->start();
        }
        catch (std::runtime_error const&)
        {
            server.reset();
        }
    }
    REQUIRE(server);
    // The status line, empty after `seconds` without an answer.
    auto const get = [&](std::string const& path, int seconds) {
        int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        timeval const tv{seconds, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<std::uint16_t>(server->port()));
        std::string answer;
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0)
        {
            auto const request = "GET " + path + " HTTP/1.1\r\n\r\n";
            ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
            char buffer[64] = {};
            auto const n = ::recv(fd, buffer, sizeof buffer, 0);
            answer.assign(buffer, n > 0 ? static_cast<std::size_t>(n) : 0);
        }
        ::close(fd);
        return answer.substr(0, 12);
    };
    bench.channels->startAll();
    REQUIRE(within(5s, [&] { return bench.written(bench.video()); }));
    REQUIRE(get("/readyz", 2) == "HTTP/1.1 200");

    bench.input.hangInStop = true;
    bench.ch.commitBatchHintVideo = 2; // restarts the channel
    std::thread restart([&] { (void)bench.channels->applyChannels({bench.ch}); });
    std::this_thread::sleep_for(200ms);
    CHECK(get("/readyz", 1).empty()); // still waits
    for (int i = 0; i < 3; ++i)
    {
        CHECK(get("/livez", 2) == "HTTP/1.1 200");
    }
    bench.input.hangInStop = false;
    restart.join();
    CHECK(within(5s, [&] { return get("/readyz", 2) == "HTTP/1.1 200"; }));
}
