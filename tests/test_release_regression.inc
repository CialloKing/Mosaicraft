#include "core/NormalizeService.h"
#include "core/OutputPublication.h"
#include "core/ProjectService.h"
#include "core/SmartCrop.h"
#include <future>
#include <memory>
#include <png.h>
#include <zlib.h>
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

TEST_CASE("concurrent readers reject an old WAL library without changing it")
{
    TempWorkspace workspace;
    const auto db = utf8(workspace.root / "old.db");
    const auto wal = db + "-wal";
    sqlite3 *raw = nullptr;
    const int rc = sqlite3_open(db.c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writer(raw, sqlite3_close);
    REQUIRE(rc == SQLITE_OK);
    REQUIRE(sqlite3_exec(writer.get(), "PRAGMA journal_mode=WAL; CREATE TABLE images(use_count);"
        "INSERT INTO images VALUES (9)", nullptr, nullptr, nullptr) == SQLITE_OK);
    const auto databaseBytes = readBytesUnicode(db);
    const auto walBytes = readBytesUnicode(wal);
    REQUIRE_FALSE(walBytes.empty());
    std::vector<std::future<std::string>> readers;
    for (int i = 0; i < 4; ++i)
    {
        readers.push_back(std::async(std::launch::async, [&db]
        {
            return DatabaseService().stats({db}).status.runtime.diagnostic.code;
        }));
    }
    for (auto &reader : readers)
    {
        CHECK(reader.get() == "library_incompatible");
    }
    CHECK(readBytesUnicode(db) == databaseBytes);
    CHECK(readBytesUnicode(wal) == walBytes);
    CHECK_FALSE(fs::exists(workspace.root / ".mosaicraft-backups"));
}

TEST_CASE("same-size PNG normalization preserves indexed pixels and ancillary chunks")
{
    TempWorkspace workspace;
    using Bytes = std::vector<uint8_t>;
    auto append32 = [](Bytes &out, uint32_t value)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            out.push_back(static_cast<uint8_t>(value >> shift));
        }
    };
    auto chunk = [&](Bytes &out, const char (&type)[5], const Bytes &data)
    {
        append32(out, static_cast<uint32_t>(data.size()));
        const size_t start = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), data.begin(), data.end());
        append32(out, crc32(0, out.data() + start, static_cast<uInt>(4 + data.size())));
    };
    Bytes head{137, 80, 78, 71, 13, 10, 26, 10}, tail;
    chunk(head, "IHDR", {0, 0, 0, 32, 0, 0, 0, 32, 8, 3, 0, 0, 0});
    chunk(head, "PLTE", {0, 1, 2, 3, 4, 5});
    chunk(head, "tRNS", {0, 255});
    chunk(tail, "tEXt", {'A', 'u', 't', 'h', 'o', 'r', 0, 'M'});
    chunk(tail, "IEND", {});
    Bytes scanlines(33 * 32, 0);
    for (size_t row = 0; row < 32; ++row)
    {
        for (size_t x = 1; x < 33; x += 2)
        {
            scanlines[row * 33 + x] = 1;
        }
    }
    uLongf length = compressBound(static_cast<uLongf>(scanlines.size()));
    Bytes data(length);
    REQUIRE(compress2(data.data(), &length, scanlines.data(), static_cast<uLong>(scanlines.size()), 0) == Z_OK);
    auto original = head;
    chunk(original, "IDAT", {data.front()});
    chunk(original, "IDAT", Bytes(data.begin() + 1, data.begin() + length));
    original.insert(original.end(), tail.begin(), tail.end());
    const auto source = utf8(workspace.inputDir() / "input.PNG");
    REQUIRE(writeBytesUnicode(source, original));
    auto request = makeBuildRequest(workspace);
    request.outputDir = utf8(workspace.outputDir());
    request.normalizeWidth = request.normalizeHeight = 32;
    RuntimeContext runtime(false);
    REQUIRE(normalizeImages(request, runtime).ok);
    const auto output = fs::directory_iterator(workspace.outputDir())->path();
    CHECK(utf8(output.filename()) == "input.PNG");
    const auto packed = readBytesUnicode(utf8(output));
    REQUIRE(packed.size() >= head.size() + tail.size() + 12);
    CHECK(packed.size() < original.size());
    CHECK(std::equal(head.begin(), head.end(), packed.begin()));
    CHECK(std::equal(tail.rbegin(), tail.rend(), packed.rbegin()));
    const auto *idat = packed.data() + head.size();
    const auto compressed = packed.size() - head.size() - tail.size() - 12;
    REQUIRE(png_get_uint_32(idat) == compressed);
    Bytes restored(scanlines.size());
    length = static_cast<uLongf>(restored.size());
    REQUIRE(uncompress(restored.data(), &length, idat + 8, static_cast<uLong>(compressed)) == Z_OK);
    CHECK(length == scanlines.size());
    CHECK(restored == scanlines);
    CHECK(readBytesUnicode(source) == original);

    ImageNormalizer normalizer(32, 32);
    ImageNormalizer::StandaloneTimings timings;
    const auto pipelineOutput = utf8(workspace.outputDir() / "pipeline.PNG");
    bool saved = false;
    detail::runSmartCropPipeline(normalizer, 1, [&](size_t) { return detail::NormalizePaths{source, pipelineOutput}; },
                                 [&](bool ok) { saved = ok; }, timings);
    REQUIRE(saved);
    CHECK(readBytesUnicode(pipelineOutput) == packed);
}

TEST_CASE("smart crop isolates only a repeated input failure with a healthy session")
{
    detail::CropImageRecovery recovery;
    int attempts = 0, probes = 0;
    const auto fail = [&](bool) -> SmartCropAnalysis
    {
        ++attempts;
        throw SmartCropError("smart_crop_cuda_inference", "input too large", SmartCropCudaFault::OutOfMemory);
    };
    const auto probe = [&]()
    {
        ++probes;
    };
    CHECK_FALSE(SmartCropError("smart_crop_model", "bad graph").canRetryImage());
    CHECK_FALSE(SmartCropError("smart_crop_cuda_inference", "lost context", SmartCropCudaFault::RestartRequired).canRetryImage());
    CHECK_THROWS_WITH(recovery.run(fail, probe), "smart_crop_cuda_inference: input too large");
    CHECK(attempts == 2);
    CHECK(probes == 2);
    CHECK_THROWS_WITH(recovery.run(fail, probe, true), "smart_crop_cuda_inference: input too large");
    CHECK_THROWS_AS(recovery.run(fail, probe), SmartCropError);
    recovery.run([](bool)
    {
        return SmartCropAnalysis{};
    }, probe);
    CHECK_THROWS_WITH(recovery.run(fail, []()
    {
        throw SmartCropError("smart_crop_model", "probe failed");
    }, true), "probe failed");

    if (smartCropAvailable())
    {
        TempWorkspace workspace;
        const auto source = workspace.inputDir() / "bad.png";
        requireWriteImage(source, cv::Mat(24, 36, CV_8UC3, cv::Scalar(1, 12, 23)));
        RuntimeContext runtime;
        ImageNormalizer normalizer(16, 16, [&](const cv::Mat &)
        {
            return recovery.run(fail, probe);
        }, nullptr, &runtime);
        CHECK_FALSE(normalizer.processStandaloneImage(utf8(source), utf8(workspace.outputDir() / "bad.png")));
        const auto skipped = runtime.snapshot().warnings.at("source_skipped");
        CHECK(skipped.paths == std::vector<std::string>{utf8(source)});
        CHECK(skipped.message.find("input too large") != std::string::npos);
    }
}

TEST_CASE("smart crop pipeline preserves order, skips bad input and drains only earlier outputs on inference failure")
{
    TempWorkspace workspace;
    const auto output = workspace.root / "pipelined";
    fs::create_directory(output);
    requireWriteImage(workspace.inputDir() / "0.png", cv::Mat(24, 36, CV_8UC3, cv::Scalar(1, 12, 23)));
    REQUIRE(writeBytesUnicode(utf8(workspace.inputDir() / "1.png"), {0, 1, 2}));
    requireWriteImage(workspace.inputDir() / "2.png", cv::Mat(96, 53, CV_8UC3, cv::Scalar(2, 10, 20)));
    requireWriteImage(workspace.inputDir() / "3.png", cv::Mat(36, 27, CV_8UC3, cv::Scalar(3, 10, 20)));
    const auto paths = [&](size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(output / name)};
    };
    bool injectFailure = false;
    ImageNormalizer normalizer(16, 16, [&](const cv::Mat &image)
    {
        if (injectFailure && image.at<cv::Vec3b>(0, 0)[0] == 2)
        {
            throw SmartCropError("smart_crop_cuda_inference", "injected strict CUDA fault", SmartCropCudaFault::Retryable);
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> completed;
    const auto complete = [&](bool ok) { completed.push_back(ok); };
    // Force the larger image to use the over-budget path without a large fixture.
    detail::runSmartCropPipeline(normalizer, 4, paths, complete, timings, 8192);
    CHECK(completed == std::vector<int>{1, 0, 1, 1});
    for (size_t i : {0, 2, 3})
    {
        const auto [input, pipelined] = paths(i);
        const auto serial = utf8(workspace.outputDir() / (std::to_string(i) + ".png"));
        REQUIRE(normalizer.processStandaloneImage(input, serial));
        CHECK(readBytesUnicode(pipelined) == readBytesUnicode(serial));
    }
    if (smartCropAvailable())
    {
        for (const auto &entry : fs::directory_iterator(output))
        {
            fs::remove(entry.path());
        }
        injectFailure = true;
        completed.clear();
        CHECK_THROWS_AS(detail::runSmartCropPipeline(normalizer, 4, paths, complete, timings), SmartCropError);
        CHECK(completed == std::vector<int>{1, 0});
        CHECK(fs::exists(output / "0.png"));
        CHECK_FALSE(fs::exists(output / "2.png"));
        CHECK_FALSE(fs::exists(output / "3.png"));
    }
}

TEST_CASE("dual crop reuses a free device behind a slow head without publishing past failure")
{
    if (!smartCropAvailable())
    {
        return;
    }
    TempWorkspace workspace;
    const auto output = workspace.outputDir();
    for (int i = 0; i < 8; ++i)
    {
        const cv::Size size = i == 0 ? cv::Size(16, 16) : cv::Size(24, 20);
        requireWriteImage(workspace.inputDir() / (std::to_string(i) + ".png"), cv::Mat(size, CV_8UC3, cv::Scalar(i, 1, 2)));
    }
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(output / name)};
    };
    const auto [firstSource, firstOutput] = paths(0);
    const auto expected = utf8(workspace.root / "serial-first.png");
    // Even a same-size PNG can be compacted by the original standalone path.
    REQUIRE(ImageNormalizer(16, 16).processStandaloneImage(firstSource, expected));
    std::promise<void> vulkanStarted, laterCudaStarted;
    auto vulkanReady = vulkanStarted.get_future();
    auto laterCudaReady = laterCudaStarted.get_future();
    bool reusedBeforeHead = false;
    ImageNormalizer cuda(16, 16, [&](const cv::Mat &image)
    {
        const auto index = image.at<cv::Vec3b>(0, 0)[0];
        if (index == 1)
        {
            vulkanReady.wait_for(std::chrono::seconds(3));
        }
        if (index == 4)
        {
            laterCudaStarted.set_value();
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer vulkan(16, 16, [&](const cv::Mat &image)
    {
        if (image.at<cv::Vec3b>(0, 0)[0] == 2)
        {
            vulkanStarted.set_value();
            // The old one-slot handoff could not run both successors before this head.
            reusedBeforeHead = laterCudaReady.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
            throw SmartCropError("smart_crop_vulkan_inference", "injected failure before completed successors");
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> completed;
    constexpr std::size_t queueBudget = 32 * 1024;
    CHECK_THROWS_AS(detail::runDualSmartCropPipeline(cuda, vulkan, 8, paths, [&](bool ok)
    {
        completed.push_back(ok);
    }, timings, queueBudget), SmartCropError);
    CHECK(reusedBeforeHead);
    CHECK(timings.dualOverlapMs > 0);
    CHECK(timings.dualPendingPeak >= 3);
    CHECK(timings.dualQueuePeakBytes <= queueBudget * 3 / 4);
    CHECK(completed == std::vector<int>{1, 1});
    CHECK(readBytesUnicode(firstOutput) == readBytesUnicode(expected));
    CHECK(fs::exists(output / "1.png"));
    CHECK_FALSE(fs::exists(output / "2.png"));
    CHECK_FALSE(fs::exists(output / "3.png"));
    CHECK_FALSE(fs::exists(output / "4.png"));
}

TEST_CASE("same-device crop drains before a large image and retries CUDA faults on the primary")
{
    if (!smartCropAvailable())
    {
        return;
    }
    bool enoughMemory = true;
    bool largeSecondary = false;
    bool singleLane = false;
    SmartCropCudaFault fault = SmartCropCudaFault::None;
    SUBCASE("both lanes, including a large-image fence")
    {
    }
    SUBCASE("more than four million pixels can run on the second lane when memory fits")
    {
        largeSecondary = true;
    }
    SUBCASE("a failed secondary returns its decoded image")
    {
        fault = SmartCropCudaFault::OutOfMemory;
    }
    SUBCASE("a shared device fault stops CUDA before replay")
    {
        fault = SmartCropCudaFault::RestartRequired;
    }
    SUBCASE("the memory check keeps all work on the primary")
    {
        enoughMemory = false;
    }
    SUBCASE("a single session retries with its models serialized")
    {
        singleLane = true;
        enoughMemory = false;
        fault = SmartCropCudaFault::OutOfMemory;
    }

    TempWorkspace workspace;
    for (int i = 0; i < 4; ++i)
    {
        const auto size = i == 1 && largeSecondary ? cv::Size(2200, 2000) :
                          i == 2 ? cv::Size(60, 32) : cv::Size(24, 20);
        requireWriteImage(workspace.inputDir() / (std::to_string(i) + ".png"), cv::Mat(size, CV_8UC3, cv::Scalar(i, 1, 2)));
    }
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(workspace.outputDir() / name)};
    };
    std::promise<void> secondaryStarted;
    auto ready = secondaryStarted.get_future();
    std::atomic<bool> secondaryActive{false}, released{false};
    std::atomic<bool> stoppedCuda{false};
    bool drained = false, retried = false, serialized = false, replayedSerially = false;
    ImageNormalizer primary(16, 16, [&](const cv::Mat &image)
    {
        const auto index = image.at<cv::Vec3b>(0, 0)[0];
        if (index == 0 && enoughMemory)
        {
            ready.wait_for(std::chrono::seconds(3));
        }
        if (index == 1)
        {
            if (singleLane && !serialized)
            {
                throw SmartCropError("smart_crop_cuda_inference", "injected primary CUDA fault", fault);
            }
            retried = true;
            replayedSerially = serialized;
        }
        if (index == 2)
        {
            drained = !secondaryActive && (fault == SmartCropCudaFault::None || released);
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer secondary(16, 16, [&](const cv::Mat &image)
    {
        secondaryActive = true;
        if (image.at<cv::Vec3b>(0, 0)[0] == 1)
        {
            secondaryStarted.set_value();
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            if (fault != SmartCropCudaFault::None)
            {
                throw SmartCropError("smart_crop_cuda_inference", "injected secondary CUDA fault", fault);
            }
        }
        secondaryActive = false;
        return SmartCropAnalysis{};
    });
    const detail::CudaCropPipelinePolicy policy{
        [&]()
        {
            const auto free = enoughMemory ? 8ull * 1024 * 1024 * 1024 : 1ull * 1024 * 1024 * 1024;
            return detail::CudaCropMemory{free};
        },
        [&]()
        {
            return !stoppedCuda;
        },
        [&](std::size_t)
        {
            secondaryActive = false;
            released = true;
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [&](const SmartCropError &)
        {
            stoppedCuda = true;
        },
        []()
        {
        }, 0, {}, false, false, [&]()
        {
            serialized = true;
        }};
    std::vector<int> completed;
    ImageNormalizer::StandaloneTimings timings;
    detail::CudaCropPipelineStats stats;
    std::vector<ImageNormalizer> normalizers;
    normalizers.push_back(std::move(primary));
    if (!singleLane)
    {
        normalizers.push_back(std::move(secondary));
    }
    detail::runCudaCropPipeline(normalizers, 4, paths, [&](bool ok)
    {
        completed.push_back(ok);
    }, timings, policy, stats, nullptr, largeSecondary ? 64 * 1024 * 1024 : 12 * 1024);
    CHECK((drained || largeSecondary || singleLane));
    CHECK(retried == (!enoughMemory || fault != SmartCropCudaFault::None));
    CHECK(stoppedCuda == (fault == SmartCropCudaFault::RestartRequired));
    CHECK(completed == std::vector<int>{1, 1, 1, 1});
    CHECK((timings.dualOverlapMs > 0) == enoughMemory);
    CHECK(stats.retries == (fault == SmartCropCudaFault::None ? 0 : 1));
    CHECK(replayedSerially == (fault != SmartCropCudaFault::None));
}

TEST_CASE("online CUDA crop bounds lookahead and gives the blocked head an exclusive turn")
{
    if (!smartCropAvailable())
    {
        return;
    }
    using namespace detail;
    TempWorkspace workspace;
    const auto smallPath = workspace.inputDir() / "small.png";
    const auto largePath = workspace.inputDir() / "large.png";
    requireWriteImage(smallPath, cv::Mat(32, 48, CV_8UC3, cv::Scalar(1, 2, 3)));
    requireWriteImage(largePath, cv::Mat(2300, 1800, CV_8UC3, cv::Scalar(2, 3, 4)));

    CudaCropTuner tuner(128, 2, {}, {}, true);
    CudaCropSample baseline;
    baseline.processed = baseline.saved = baseline.cudaImages = 8;
    baseline.seconds = 1;
    for (int i = 0; i < 8; ++i)
    {
        baseline.workload.add(1024, true);
    }
    tuner.completeOnline(baseline, CudaCropTuner::Clock::now());
    REQUIRE(tuner.desiredSessions() == 2);

    std::promise<void> fourthBypass;
    auto ready = fourthBypass.get_future();
    std::atomic<int> inAuxiliary{0};
    std::atomic<bool> auxiliaryWarm{false};
    int bypasses = 0;
    bool started = false, largeWasExclusive = false, fourBypassesObserved = false;
    std::vector<ImageNormalizer> lanes;
    lanes.emplace_back(16, 16, [&](const cv::Mat &image)
    {
        if (!std::exchange(started, true))
        {
            fourBypassesObserved = ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        }
        if (image.rows == 2300)
        {
            largeWasExclusive = inAuxiliary == 0;
        }
        return SmartCropAnalysis{};
    });
    lanes.emplace_back(16, 16, [&](const cv::Mat &)
    {
        ++inAuxiliary;
        auxiliaryWarm = true;
        if (++bypasses == 4)
        {
            fourthBypass.set_value();
        }
        --inAuxiliary;
        return SmartCropAnalysis{};
    });
    const CudaCropPipelinePolicy policy{
        [&]()
        {
            // The second session's newly resident allocations reduce the live free reading.
            return CudaCropMemory{(auxiliaryWarm ? 1700ull : 2048ull) * 1024 * 1024};
        },
        []()
        {
            return true;
        },
        [](std::size_t)
        {
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [](const SmartCropError &)
        {
        },
        []()
        {
        }};
    ImageNormalizer::StandaloneTimings timings;
    CudaCropPipelineStats stats;
    std::vector<std::size_t> published;
    const LibraryEncodingOptions encoding;
    const CudaCropLibraryOutput library{encoding, [&](std::size_t index, cv::Mat pixels)
    {
        if (!pixels.empty())
        {
            published.push_back(index);
        }
    }};
    runCudaCropPipeline(lanes, 10, [&](std::size_t index)
    {
        return NormalizePaths{utf8(index == 1 ? largePath : smallPath),
                              utf8(workspace.outputDir() / (std::to_string(index) + ".png"))};
    }, {}, timings, policy, stats, &tuner, 256ull * 1024 * 1024, &library);
    CHECK(fourBypassesObserved);
    CHECK(stats.memoryBypasses == 4);
    CHECK(largeWasExclusive);
    CHECK(published == std::vector<std::size_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
}

TEST_CASE("online CUDA tuning retries inconclusive windows and requires sustained parallelism")
{
    using namespace detail;
    using namespace std::chrono_literals;
    CudaCropTuner tuner(256, 2, {}, {}, true);
    const auto sample = [](double seconds, bool parallel, int images = 16)
    {
        CudaCropSample window;
        window.processed = window.saved = window.cudaImages = images;
        window.seconds = seconds;
        window.activeSeconds[parallel ? 2 : 1] = seconds;
        window.peak = 2; // A brief spike alone must not qualify a comparison.
        window.laneImages[0] = parallel ? images / 2 : images;
        window.laneImages[1] = parallel ? images / 2 : 0;
        window.inputFormats[1] = window.outputFormats[1] = images;
        window.soloSeconds[1] = seconds;
        window.soloImages[1] = images;
        for (int i = 0; i < images; ++i)
        {
            window.workload.add(1'000'000, true);
        }
        return window;
    };
    const auto now = CudaCropTuner::Clock::time_point{};
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now);
    REQUIRE(tuner.desiredSessions() == 2);
    for (int i = 0; i < 16; ++i)
    {
        tuner.admitted();
    }
    tuner.completeOnline(sample(1.0, false), now + 1s);
    CHECK(tuner.validTrials() == 0);
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now + 5s);
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now + 6s);
    REQUIRE(tuner.desiredSessions() == 2);
    for (int window = 0; window < 2; ++window)
    {
        for (int i = 0; i < 16; ++i)
        {
            tuner.admitted();
        }
        tuner.completeOnline(sample(1.5, true), now + (8 + window) * 1s);
        CHECK(tuner.validTrials() == static_cast<std::size_t>(window));
    }
    CHECK(tuner.selected() == 2);
    CHECK(tuner.positions() == 48);

    tuner.completeOnline(sample(2.0, true), now + 14s);
    tuner.completeOnline(sample(2.0, true), now + 15s);
    REQUIRE(tuner.desiredSessions() == 1);
    CHECK(tuner.onlineWindowComplete(8, 1.0));
    for (int window = 0; window < 2; ++window)
    {
        for (int i = 0; i < 8; ++i)
        {
            tuner.admitted();
        }
        tuner.completeOnline(sample(1.0, false, 8), now + (16 + window) * 1s);
    }
    CHECK(tuner.selected() == 1);
    CHECK(tuner.slowdowns() == 1);
    CHECK(tuner.positions() == 64);

    CudaCropTuner longJob(1024, 3, {}, {}, true);
    longJob.completeOnline(sample(2.0, false, 64), now);
    REQUIRE(longJob.desiredSessions() == 2);
    CHECK_FALSE(longJob.onlineWindowComplete(47, 4.0));
    CHECK(longJob.onlineWindowComplete(48, 4.0));
}

TEST_CASE("CUDA crop tuning respects short budgets and selects the smallest near-best eligible lane count")
{
    using namespace detail;
    constexpr std::uint64_t mib = 1024ull * 1024, gib = 1024 * mib;
    CHECK(cudaCropSessionLimit(127, 0, 16, 128, true, {32 * gib}) == 1);
    CHECK(cudaCropSessionLimit(128, 0, 16, 128, true, {32 * gib}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {32 * gib}) == 8);
    CHECK(cudaCropSessionLimit(1024, 0, 4, 128, true, {32 * gib}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 24, true, {32 * gib}) == 3);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, false, {32 * gib}) == 1);
    constexpr auto dispatchBudget = gib + 512 * mib + 256 * mib;
    CHECK(cudaCropMemoryFits({dispatchBudget}, gib, 512 * mib));
    CHECK_FALSE(cudaCropMemoryFits({dispatchBudget - 1}, gib, 512 * mib));
    const auto startupBudget = 2 * cudaCropImageBytes(4'000'000) + kCudaCropSessionBytes + 256 * mib;
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {startupBudget}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {startupBudget - 1}) == 1);

    const std::array<double, 9> fps{0, 12.5, 19.8, 18.0, 27.6, 28.1, 27.8, 26.2, 24.3};
    for (const auto total : {127u, 128u, 129u, 1023u, 1024u, 4096u})
    {
        CudaCropTuner tuner(total, 8, [](const CudaCropWorkload &)
        {
            return 6;
        });
        CudaCropTuner::Clock::time_point now;
        int firstExtra = 0;
        for (std::size_t written = 0; written < total;)
        {
            const auto phase = tuner.next();
            REQUIRE(phase.images > 0);
            CudaCropSample sample;
            for (std::size_t i = 0; i < phase.images; ++i)
            {
                sample.workload.add(1'000'000, i % 2 == 0);
            }
            sample.saved = sample.cudaImages = phase.images;
            sample.seconds = phase.images / fps[phase.sessions];
            sample.peak = phase.sessions;
            if (!firstExtra && phase.tuning && phase.sessions > 1)
            {
                firstExtra = phase.sessions;
            }
            now += std::chrono::seconds(3);
            tuner.complete(sample, now);
            written += phase.images;
        }
        CHECK(tuner.positions() <= std::min<std::size_t>(2048, total / 4));
        if (total == 127)
        {
            CHECK(tuner.selected() == 1);
            CHECK(tuner.positions() == 0);
        }
        else if (total < 1024)
        {
            CHECK(tuner.selected() == 2);
            CHECK(tuner.validTrials() == 1);
            CHECK(tuner.positions() == 4 * std::min<std::size_t>(32, total / 16));
        }
        else
        {
            CHECK(tuner.cacheHit());
            CHECK(firstExtra == 6);
            if (total == 4096)
            {
                CHECK(tuner.validTrials() == 7);
                CHECK(tuner.selected() == 4);
            }
        }
    }
    CudaCropTuner full(8192, 8);
    for (std::size_t written = 0; written < 8192;)
    {
        const auto phase = full.next();
        REQUIRE(phase.images > 0);
        CudaCropSample sample;
        for (std::size_t i = 0; i < phase.images; ++i)
        {
            sample.workload.add(1'000'000, false);
        }
        sample.saved = sample.cudaImages = phase.images;
        sample.seconds = phase.images / fps[phase.sessions];
        sample.peak = phase.sessions;
        full.complete(sample, {});
        written += phase.images;
    }
    CHECK(full.validTrials() == 7);
    CHECK(full.selected() == 4);
    REQUIRE(full.result());
    CHECK(full.result()->sessions == 4);
}

TEST_CASE("CUDA crop tuning drops a degraded lane count and preserves its cooldown")
{
    using namespace detail;
    CudaCropTuner tuner(2048, 2);
    CudaCropTuner::Clock::time_point now;
    const auto record = [&](CudaCropTuner::Phase phase, double fps, std::uint64_t pixels)
    {
        CudaCropSample sample;
        for (std::size_t i = 0; i < phase.images; ++i)
        {
            sample.workload.add(pixels, false);
        }
        sample.saved = sample.cudaImages = phase.images;
        sample.peak = phase.sessions;
        sample.seconds = phase.images / fps;
        now += std::chrono::seconds(1);
        tuner.complete(sample, now);
    };
    auto phase = tuner.next();
    while (phase.tuning)
    {
        record(phase, phase.sessions == 1 ? 10 : 15, 1'000'000);
        phase = tuner.next();
    }
    REQUIRE(tuner.selected() == 2);
    record(phase, 15, 1'000'000);
    record(tuner.next(), 12, 1'000'000);
    CHECK(tuner.selected() == 2);
    record(tuner.next(), 12, 1'000'000);
    CHECK(tuner.selected() == 1);
    CHECK(tuner.slowdowns() == 1);
    record(tuner.next(), 10, 1'000'000);
    record(tuner.next(), 10, 3'000'000);
    record(tuner.next(), 10, 3'000'000);
    CHECK_FALSE(tuner.next().tuning);
}

TEST_CASE("CUDA crop workers preserve the published prefix after a contract failure")
{
    if (!smartCropAvailable())
    {
        return;
    }
    TempWorkspace work;
    for (int i = 0; i < 10; ++i)
    {
        requireWriteImage(work.inputDir() / (std::to_string(i) + ".png"), cv::Mat(24, 20, CV_8UC3, cv::Scalar(i, 12, 34)));
    }
    std::mutex mutex;
    std::condition_variable changed;
    // Leave one CPU slot for the reader while the mock inference calls wait at the barrier.
    const auto laneCount = std::min(8u, std::max(2u, cpuLimit()) - 1);
    const auto failureIndex = std::max(1u, laneCount - 1);
    unsigned waiting = 0;
    std::vector<std::thread::id> owners(laneCount);
    std::atomic<bool> synchronized{true};
    std::atomic<bool> releasedOnOwner{true};
    std::vector<ImageNormalizer> lanes;
    for (std::size_t lane = 0; lane < owners.size(); ++lane)
    {
        lanes.emplace_back(16, 16, [&, lane](const cv::Mat &image)
        {
            owners[lane] = std::this_thread::get_id();
            const auto index = image.at<cv::Vec3b>(0, 0)[0];
            if (index < laneCount)
            {
                std::unique_lock lock(mutex);
                if (++waiting == laneCount)
                {
                    changed.notify_all();
                }
                if (!changed.wait_for(lock, std::chrono::seconds(2), [&]()
                {
                    return waiting == laneCount;
                }))
                {
                    synchronized = false;
                }
            }
            if (index == failureIndex)
            {
                throw SmartCropError("test_crop_contract", "injected invalid tensor");
            }
            return SmartCropAnalysis{};
        });
    }
    constexpr std::uint64_t gib = 1024ull * 1024 * 1024;
    const detail::CudaCropPipelinePolicy policy{
        [gib]()
        {
            return detail::CudaCropMemory{32 * gib};
        },
        []()
        {
            return true;
        },
        [&](std::size_t lane)
        {
            if (owners[lane] != std::this_thread::get_id())
            {
                releasedOnOwner = false;
            }
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [](const SmartCropError &)
        {
        },
        []()
        {
        }};
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(work.inputDir() / name), utf8(work.outputDir() / name)};
    };
    detail::CudaCropPipelineStats stats;
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> saved;
    const auto complete = [&](bool ok)
    {
        saved.push_back(ok);
    };
    CHECK_THROWS_AS(detail::runCudaCropPipeline(lanes, 10, paths, complete, timings, policy, stats), SmartCropError);
    CHECK(synchronized);
    CHECK(stats.peak == static_cast<int>(laneCount));
    CHECK(saved == std::vector<int>(failureIndex, 1));
    for (unsigned index = 0; index < 10; ++index)
    {
        CHECK(fs::exists(work.outputDir() / (std::to_string(index) + ".png")) == (index < failureIndex));
    }
    CHECK(releasedOnOwner);
}

TEST_CASE("CUDA crop cache matches the workload and behaves like a miss when unavailable")
{
    TempWorkspace workspace;
    const auto path = workspace.root / "cache" / "tuning.sqlite3";
    detail::CudaCropCache cache(path, "test-driver-and-model");
    detail::CudaCropWorkload workload, larger;
    for (int i = 0; i < 32; ++i)
    {
        workload.add(1'000'000, i % 2 != 0);
        larger.add(4'000'000, i % 2 != 0);
    }
    CHECK(cache.hint(workload, 8) == 0);
    CHECK_FALSE(fs::exists(path));
    cache.save({workload, 4});
    CHECK(cache.hint(workload, 8) == 4);
    CHECK(cache.hint(workload, 3) == 0);
    CHECK(cache.hint(larger, 8) == 0);
    CHECK(detail::CudaCropCache(path, "updated-driver").hint(workload, 8) == 0);
}

TEST_CASE("library add drops only oversized PNG iTXt from the saved copy")
{
    TempWorkspace workspace;
    auto request = makeBuildRequest(workspace);
    request.backend = BackendPolicy::Cpu;
    const cv::Size size(request.normalizeWidth, request.normalizeHeight);
    requireWriteImage(workspace.inputDir() / "seed.png", cv::Mat::zeros(size, CV_8UC3));
    REQUIRE(BuildService().run(request).ok);

    const auto insertText = [](std::vector<uint8_t>& png, size_t textSize)
    {
        constexpr size_t dataSize = 6;
        const auto length = static_cast<png_uint_32>(dataSize + textSize);
        // 合法的未压缩 iTXt：一个字符的关键字，以及空语言和翻译字段。
        std::vector<uint8_t> chunk(length + 12, 'x');
        png_save_uint_32(chunk.data(), length);
        std::copy_n("iTXtK", 5, chunk.data() + 4);
        std::fill_n(chunk.data() + 9, 5, 0);
        png_save_uint_32(chunk.data() + 8 + length, crc32(0, chunk.data() + 4, length + 4));
        png.insert(png.begin() + 33, chunk.begin(), chunk.end());
    };
    std::vector<uint8_t> expected;
    REQUIRE(cv::imencode(".png", cv::Mat(size, CV_8UC3, cv::Scalar(20, 90, 170)), expected));
    insertText(expected, 12);
    auto original = expected;
    insertText(original, 8'000'000);
    const auto input = utf8(workspace.emptyInputDir() / "oversized.PNG");
    REQUIRE(writeBytesUnicode(input, original));
    request.appendMode = true;
    request.inputDir = utf8(workspace.emptyInputDir());
    const auto result = BuildService().run(request);
    REQUIRE_MESSAGE(result.ok, result.message);

    Database database(request.dbPath);
    const auto records = database.metadataRecords(false);
    REQUIRE(records.size() == 2);
    const auto repaired = std::find_if(records.begin(), records.end(), [](const auto& record)
    {
        return u8path(record.filePath).extension() == ".PNG";
    });
    REQUIRE(repaired != records.end());
    CHECK(readBytesUnicode(repaired->filePath) == expected);
    CHECK(readBytesUnicode(input) == original);
}

TEST_CASE("portable HTML stays renderable after relocation and rejects corrupt manifests")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    auto build = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(build).ok);
    auto mosaic = makeMosaicRequest(workspace);
    const auto original = workspace.outputDir() / "artwork";
    mosaic.outputPath = utf8(original);
    mosaic.config.outputMode = OutputMode::Html;
    mosaic.config.formatExplicit = false;
    RuntimeContext create(false);
    const auto created = MosaicService().run(mosaic, create);
    INFO(created.runtime.diagnostic.message);
    REQUIRE(created.ok);
    const auto relocated = workspace.root / u8path(u8"移动 后的作品");
    // 刚写完的目录可能被临时占用，沿用正式发布路径的重命名重试。
    std::error_code moveError;
    renameOutput(original, relocated, moveError);
    REQUIRE_MESSAGE(!moveError, moveError.message());
    renameOutput(workspace.libraryDir(), workspace.root / "offline", moveError);
    REQUIRE_MESSAGE(!moveError, moveError.message());
    ProjectService project;
    ProjectRequest request;
    request.projectPath = utf8(relocated);
    request.outputPath = utf8(workspace.root / "portable.zip");
    request.deep = true;
    auto run = [&](auto method)
    {
        RuntimeContext runtime(false);
        return (project.*method)(request, runtime).ok;
    };
    REQUIRE(run(&ProjectService::check));
    SUBCASE("store entries by default")
    {
        CHECK(request.zipCompressionLevel == 0);
    }
    SUBCASE("deflate manifest and resources")
    {
        request.zipCompressionLevel = 9;
    }
    RuntimeContext packRuntime(false);
    REQUIRE(project.pack(request, packRuntime).ok);
    const auto archive = readBytesUnicode(request.outputPath);
    RuntimeContext repeatPackRuntime(false);
    CHECK_FALSE(project.pack(request, repeatPackRuntime).ok);
    CHECK(readBytesUnicode(request.outputPath) == archive);
    const auto manifestPath = utf8(relocated / "project.json");
    const auto bytes = readBytesUnicode(manifestPath);
    const auto manifest = nlohmann::json::parse(bytes);
    const auto sourcePath = utf8(relocated / u8path(manifest.at("assets").at(0).at("path").get<std::string>()));
    const auto source = readBytesUnicode(sourcePath);
    REQUIRE_FALSE(source.empty());
    auto changed = source;
    changed.front() ^= 1;
    bool mutated = false;
    // 在预检结束后修改同等长度的资源，打包仍需核对归档里的摘要。
    RuntimeContext interrupted(false, [&](const std::string &stage)
    {
        if (stage == "packing_project")
        {
            mutated = writeBytesUnicode(sourcePath, changed);
        }
    });
    request.overwrite = true;
    const auto rejected = project.pack(request, interrupted);
    request.overwrite = false;
    REQUIRE(mutated);
    REQUIRE(writeBytesUnicode(sourcePath, source));
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.runtime.diagnostic.code == "project_pack_failed");
    CHECK(readBytesUnicode(request.outputPath) == archive);
    mz_zip_archive zip{};
    REQUIRE(mz_zip_reader_init_mem(&zip, archive.data(), archive.size(), 0));
    const std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> reader(&zip, mz_zip_reader_end);
    const auto extracted = workspace.root / "unpacked";
    const std::string top = utf8(relocated.filename()) + "/";
    for (mz_uint index = 0; index < mz_zip_reader_get_num_files(&zip); ++index)
    {
        mz_zip_archive_file_stat file{};
        REQUIRE(mz_zip_reader_file_stat(&zip, index, &file));
        CHECK(file.m_method == (request.zipCompressionLevel == 0 ? 0 : MZ_DEFLATED));
        const std::string name = file.m_filename;
        REQUIRE(name.rfind(top, 0) == 0);
        REQUIRE(name.find("..") == std::string::npos);
        REQUIRE_FALSE(file.m_is_directory);
        std::vector<uint8_t> contents(static_cast<size_t>(file.m_uncomp_size));
        REQUIRE(mz_zip_reader_extract_to_mem(&zip, index, contents.data(), contents.size(), 0));
        CHECK(contents == readBytesUnicode(utf8(relocated / u8path(name.substr(top.size())))));
        const auto path = extracted / u8path(name);
        fs::create_directories(path.parent_path());
        REQUIRE(writeBytesUnicode(utf8(path), contents));
    }
    request.outputPath = utf8(workspace.mosaicPath());
    REQUIRE(run(&ProjectService::render));
    auto rendered = readBytesUnicode(request.outputPath);
    REQUIRE_FALSE(rendered.empty());
    request.overwrite = true;
    std::atomic_bool canceled{false};
    RuntimeContext canceledOutput(false, [&](const std::string &stage)
    {
        if (stage == "writing_output")
        {
            canceled = true;
        }
    }, {}, &canceled);
    const auto canceledRender = project.render(request, canceledOutput);
    CHECK_FALSE(canceledRender.ok);
    CHECK(canceledRender.runtime.diagnostic.code == "task_canceled");
    CHECK(readBytesUnicode(request.outputPath) == rendered);

    REQUIRE(writeBytesUnicode(sourcePath, changed));
    RuntimeContext corruptOutput(false);
    const auto corruptRender = project.render(request, corruptOutput);
    REQUIRE(writeBytesUnicode(sourcePath, source));
    CHECK_FALSE(corruptRender.ok);
    CHECK(corruptRender.message.find("checksum mismatch:") != std::string::npos);
    CHECK(readBytesUnicode(request.outputPath) == rendered);
    request.overwrite = false;
    request.projectPath = utf8(extracted / relocated.filename());
    request.outputPath = utf8(workspace.root / "unpacked.png");
    REQUIRE(run(&ProjectService::check));
    REQUIRE(run(&ProjectService::render));
    CHECK(readBytesUnicode(request.outputPath) == rendered);
    request.projectPath = utf8(relocated);
    request.outputPath = utf8(workspace.mosaicPath());
    for (int mutation = 0; mutation < 5; ++mutation)
    {
        auto changed = manifest;
        switch (mutation)
        {
        case 0: changed["type"] = "unrelated-project"; break;
        case 1: changed["resources"][0]["path"] = "../outside.png"; break;
        case 2: changed["resources"][0]["sha256"] = std::string(64, '0'); break;
        case 3: changed["grid"]["columns"] = 2.5; break;
        case 4:
        {
            // 摘要不变时，深度校验仍须核对解码所得的尺寸。
            auto &asset = changed["assets"][0];
            asset["width"] = asset.at("width").get<int>() + 1;
            for (auto &resource : changed["resources"])
            {
                if (resource.at("path") == asset.at("path"))
                {
                    resource["width"] = asset.at("width");
                }
            }
            break;
        }
        }
        const auto text = changed.dump();
        REQUIRE(writeBytesUnicode(manifestPath, {text.begin(), text.end()}));
        RuntimeContext check(false);
        const auto checked = project.check(request, check);
        CHECK_FALSE(checked.ok);
        if (mutation == 4)
        {
            CHECK(checked.message.find("project resource decode or dimension mismatch: ") == 0);
        }
    }
    REQUIRE(writeBytesUnicode(manifestPath, bytes));
    request.config.outputMode = OutputMode::Html;
    request.overwrite = true;
    CHECK_FALSE(run(&ProjectService::render));
    CHECK(readBytesUnicode(request.outputPath) == rendered);
}
