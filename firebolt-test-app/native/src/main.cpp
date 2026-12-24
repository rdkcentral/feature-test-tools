/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * @author Arun Madhavan
 */

// ---------------------------------------------------------------------------
// Firebolt C++ Test Application
//
// Connects to a Firebolt endpoint and exercises every registered API module.
// Supports three run modes:
//
//   Interactive  (default)  – shows a two-level menu: module → method
//   Auto         (--auto)   – runs every method of every module in sequence
//   Piped stdin             – reads one "Module.method" name per line from stdin
//
// Example usage:
//   firebolt-test-app --url ws://127.0.0.1:9998
//   firebolt-test-app --auto
//   FIREBOLT_ENDPOINT=ws://127.0.0.1:9998 firebolt-test-app
//   echo "Device.uid" | firebolt-test-app --url ws://127.0.0.1:9998
// ---------------------------------------------------------------------------

#include "gl.h"
#include "utils.h"
#include "native_logger.hpp"

#include "tests/accessibilityTest.h"
#include "tests/actionsTest.h"
#include "tests/advertisingTest.h"
#include "tests/audioTest.h"
#include "tests/deviceTest.h"
#include "tests/discoveryTest.h"
#include "tests/displayTest.h"
#include "tests/lifecycleTest.h"
#include "tests/localizationTest.h"
#include "tests/metricsTest.h"
#include "tests/networkTest.h"
#include "tests/presentationTest.h"
#include "tests/ws_comm_tester.h"
#include "tests/SpeechSynthesisTest.h"
#include "tests/statsTest.h"
#include "tests/texttospeechTest.h"
#include "tests/VideoOutputTest.h"

#include <firebolt/firebolt.h>
#include <firebolt/client_version.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <deque>
#include <future>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <cerrno>
#include <vector>

using Json = nlohmann::json;

#define ISATTY(fd) isatty(fd)
#define STDIN_FD   fileno(stdin)

#ifndef APP_FONT_DIR
#define APP_FONT_DIR "/usr/share/fonts/ttf/"
#endif

// Initialize logger for the application with environment variable "APPLOGLEVEL" and module tag "[APP]".
struct AppLoggerConfig {
    static constexpr const char* kEnvVar = "APPLOGLEVEL";
    static constexpr const char* kTag = "[APP]";
};
using LocalLogger = RuntimeLogger<AppLoggerConfig>;

class ProgressController : public ITestProgressTracker {
private:
    enum class ReportStatus
    {
        NotTested,
        Pass,
        Fail,
        Skipped
    };

    struct ReportEntry
    {
        std::string name;
        bool isEvent;
        bool attempted;
        ReportStatus status;
        std::string details;
    };

    mutable std::mutex mtx;
    std::condition_variable cv;

    int total = 0;
    int count = 0;
    float currentPercentage = 0.0f;
    bool hasChanged = false;
    bool shutdownSignaled = false;
    bool failDetected = false;
    std::string activeReportTest_;
    std::thread::id activeReportThread_;
    std::deque<std::string> displayStatuses_;
    std::vector<std::string> eventProgressReported_;
    std::vector<std::string> validationFailures_;  // Track event validation failures
    std::vector<ReportEntry> reportEntries_;

    void appendDisplayStatus(const std::string& status)
    {
        displayStatuses_.push_back(status);
        if (displayStatuses_.size() > 14)
        {
            displayStatuses_.pop_front();
        }
        hasChanged = true;
        cv.notify_one();
    }

    void updateReportResult(const std::string& testName, bool failed,
                            const std::string& details = {})
    {
        auto it = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                               [&testName](const ReportEntry& entry) { return entry.name == testName; });
        if (it == reportEntries_.end())
        {
            reportEntries_.push_back({testName, false, true,
                                      failed ? ReportStatus::Fail : ReportStatus::Pass,
                                      details});
            return;
        }

        if (failed || it->status == ReportStatus::NotTested || it->status == ReportStatus::Skipped)
        {
            it->status = failed ? ReportStatus::Fail : ReportStatus::Pass;
        }
        if (!details.empty())
        {
            if (!it->details.empty())
            {
                it->details += "; ";
            }
            it->details += details;
        }
    }

    static const char* reportStatusName(ReportStatus status)
    {
        switch (status)
        {
            case ReportStatus::Pass: return "PASS";
            case ReportStatus::Fail: return "FAIL";
            case ReportStatus::Skipped: return "SKIPPED";
            case ReportStatus::NotTested: return "NOT TESTED";
        }
        return "NOT TESTED";
    }

    static const char* jsonStatusName(ReportStatus status)
    {
        switch (status)
        {
            case ReportStatus::Pass: return "pass";
            case ReportStatus::Fail: return "fail";
            case ReportStatus::Skipped: return "skipped";
            case ReportStatus::NotTested: return "not_tested";
        }
        return "not_tested";
    }

    static std::string utcTimestamp()
    {
        const auto now = std::chrono::system_clock::now();
        const std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
        std::tm utcTime{};
#if defined(_WIN32)
        gmtime_s(&utcTime, &nowTime);
#else
        gmtime_r(&nowTime, &utcTime);
#endif
        std::ostringstream stream;
        stream << std::put_time(&utcTime, "%Y-%m-%dT%H:%M:%SZ");
        return stream.str();
    }

public:
    void addDisplayStatus(const std::string& status)
    {
        std::lock_guard<std::mutex> lock(mtx);
        appendDisplayStatus(status);
    }

    /**
     * Sets the total number of steps for progress tracking.
     * Resets the current count and percentage to zero.
     * @param total The total number of steps.
     */
    void set_total(int total)
    {
        {
            std::lock_guard<std::mutex> lock(mtx);
            this->total = total;
            count = 0;
            currentPercentage = 0.0f;
            hasChanged = true;
        }
        cv.notify_all();
    }

    /**
     * Increments the current progress count by one.
     * Updates the current percentage and notifies waiting threads.
     */
    void increment_progress(bool failDetected = false)
    {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (total <= 0) return;
            count++;
            currentPercentage = (static_cast<float>(count) / total) * 100.0f;
            hasChanged = true;
            if (failDetected) {
                this->failDetected = true;
            }
            //DBG("Progress updated: {}/{} => {:.2f}%, failDetected={}", count, total, currentPercentage, this->failDetected);
        }
        cv.notify_one();
    }

    /**
     * Waits for the progress percentage to change.
     * @param failDetected Reference to a boolean that will be set to true if a failure was detected.
     * @return The current progress percentage, or -1.0f if shutting down.
     */
    float wait_for_percentage_change(bool &failDetected)
    {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [this]() {
            return hasChanged || shutdownSignaled;
        });

        if (shutdownSignaled) {
            return -1.0f; // Clear sentinel value indicating exit
        }

        failDetected = this->failDetected;

        hasChanged = false;
        return currentPercentage;
    }

    /**
     * Wakes up all waiting threads for shutdown.
     */
    void wake_for_shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mtx);
            shutdownSignaled = true;
        }
        cv.notify_all();
    }

    /**
     * Gets the current progress percentage.
     * @param failDetected Reference to a boolean that will be set to true if a failure was detected.
     * @return The current progress percentage.
     */
    float get_percentage(bool &failDetected)
    {
        std::lock_guard<std::mutex> lock(mtx);
        failDetected = this->failDetected;
        return currentPercentage;
    }

    /**
     * ITestProgressTracker override: Report step completion from test modules.
     * @param failDetected Whether this step failed.
     */
    void reportStepCompleted(bool failDetected = false) override
    {
        bool isReportThread = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            isReportThread = !activeReportTest_.empty() &&
                             activeReportThread_ == std::this_thread::get_id();
            if (isReportThread)
            {
                updateReportResult(activeReportTest_, failDetected);
                appendDisplayStatus(std::string(failDetected ? "FAIL " : "PASS ") + activeReportTest_);
            }
        }
        if (isReportThread)
        {
            increment_progress(failDetected);
        }
    }

    void reportEventProgressCompleted(const std::string& eventName, bool failed = false) override
    {
        bool shouldIncrement = false;
        bool shouldNotifyUi = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (failed)
            {
                this->failDetected = true;
                hasChanged = true;
                shouldNotifyUi = true;
            }
            if (std::find(eventProgressReported_.begin(), eventProgressReported_.end(), eventName) ==
                eventProgressReported_.end())
            {
                eventProgressReported_.push_back(eventName);
                shouldIncrement = true;
            }
        }
        if (shouldIncrement)
        {
            increment_progress(failed);
        }
        else if (shouldNotifyUi)
        {
            cv.notify_one();
        }
    }

    void reportStepSkipped(const std::string& details = {}) override
    {
        bool skippedEvent = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (!activeReportTest_.empty() && activeReportThread_ == std::this_thread::get_id())
            {
                auto it = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                                       [this](const ReportEntry& entry) {
                                           return entry.name == activeReportTest_;
                                       });
                if (it != reportEntries_.end())
                {
                    it->status = ReportStatus::Skipped;
                    it->details = details;
                }
                static constexpr std::string_view kSubscribeSuffix = ".subscribe";
                if (activeReportTest_.size() >= kSubscribeSuffix.size() &&
                    activeReportTest_.compare(activeReportTest_.size() - kSubscribeSuffix.size(),
                                              kSubscribeSuffix.size(), kSubscribeSuffix) == 0)
                {
                    const std::string eventName = activeReportTest_.substr(
                        0, activeReportTest_.size() - kSubscribeSuffix.size());
                    auto event = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                                              [&eventName](const ReportEntry& entry) {
                                                  return entry.name == eventName;
                                              });
                    if (event != reportEntries_.end())
                    {
                        event->status = ReportStatus::Skipped;
                        event->details = details;
                        if (std::find(eventProgressReported_.begin(), eventProgressReported_.end(), eventName) ==
                            eventProgressReported_.end())
                        {
                            eventProgressReported_.push_back(eventName);
                            skippedEvent = true;
                        }
                    }
                }
                appendDisplayStatus("SKIPPED " + activeReportTest_);
            }
        }
        increment_progress(false);
        if (skippedEvent)
        {
            increment_progress(false);
        }
    }

    /**
     * ITestProgressTracker override: Report validation failures from event handlers.
     * These are recorded, set the failDetected flag, and advance progress so auto-run doesn't stall on mismatches.
     * @param details Description of the validation failure.
     */
    void reportValidationFailure(const std::string& details) override
    {
        bool shouldIncrement = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            validationFailures_.push_back(details);
            this->failDetected = true;
            const size_t separator = details.find(':');
            const std::string eventName = details.substr(0, separator);
            if (std::find(eventProgressReported_.begin(), eventProgressReported_.end(), eventName) ==
                eventProgressReported_.end())
            {
                eventProgressReported_.push_back(eventName);
                shouldIncrement = true;
            }
        }
        if (shouldIncrement)
        {
            increment_progress(true);
        }
    }

    void beginReportTest(const std::string& testName) override
    {
        std::lock_guard<std::mutex> lock(mtx);
        activeReportTest_ = testName;
        activeReportThread_ = std::this_thread::get_id();
        appendDisplayStatus("RUNNING " + testName);
        auto it = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                               [&testName](const ReportEntry& entry) { return entry.name == testName; });
        if (it != reportEntries_.end())
        {
            it->attempted = true;
        }
    }

    void endReportTest() override
    {
        std::lock_guard<std::mutex> lock(mtx);
        activeReportTest_.clear();
        activeReportThread_ = {};
    }

    void reportEventResult(const std::string& eventName, bool failed,
                           const std::string& details = {}) override
    {
        std::lock_guard<std::mutex> lock(mtx);
        updateReportResult(eventName, failed, details);
        this->failDetected = this->failDetected || failed;
        appendDisplayStatus(std::string(failed ? "FAIL " : "PASS ") + eventName);
    }

    void reportEventSkipped(const std::string& eventName,
                            const std::string& details = {}) override
    {
        bool shouldIncrement = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            auto it = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                                   [&eventName](const ReportEntry& entry) {
                                       return entry.name == eventName;
                                   });
            if (it != reportEntries_.end())
            {
                it->status = ReportStatus::Skipped;
                it->details = details;
            }
            if (std::find(eventProgressReported_.begin(), eventProgressReported_.end(), eventName) ==
                eventProgressReported_.end())
            {
                eventProgressReported_.push_back(eventName);
                shouldIncrement = true;
            }
            appendDisplayStatus("SKIPPED " + eventName);
        }
        if (shouldIncrement)
        {
            increment_progress(false);
        }
    }

    std::vector<std::string> displayStatuses() const
    {
        std::lock_guard<std::mutex> lock(mtx);
        return {displayStatuses_.begin(), displayStatuses_.end()};
    }

    void registerReportTest(const std::string& testName, bool isEvent = false)
    {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = std::find_if(reportEntries_.begin(), reportEntries_.end(),
                               [&testName](const ReportEntry& entry) { return entry.name == testName; });
        if (it == reportEntries_.end())
        {
            reportEntries_.push_back({testName, isEvent, false, ReportStatus::NotTested, {}});
        }
    }

    void printTestReport()
    {
        std::lock_guard<std::mutex> lock(mtx);
        for (auto& entry : reportEntries_)
        {
            if (!entry.isEvent && !entry.attempted && entry.status == ReportStatus::NotTested)
            {
                entry.status = ReportStatus::Skipped;
            }
        }
        for (auto& entry : reportEntries_)
        {
            if (entry.status != ReportStatus::NotTested && entry.status != ReportStatus::Fail)
            {
                continue;
            }

            static constexpr std::string_view kUnsubscribeSuffix = ".unsubscribe";
            static constexpr std::string_view kSubscribeSuffix = ".subscribe";
            std::string subscriptionName;
            if (entry.isEvent)
            {
                subscriptionName = entry.name + std::string(kSubscribeSuffix);
            }
            else if (entry.name.size() >= kUnsubscribeSuffix.size() &&
                     entry.name.compare(entry.name.size() - kUnsubscribeSuffix.size(),
                                        kUnsubscribeSuffix.size(), kUnsubscribeSuffix) == 0)
            {
                subscriptionName = entry.name.substr(0, entry.name.size() - kUnsubscribeSuffix.size()) +
                                   std::string(kSubscribeSuffix);
            }

            if (subscriptionName.empty())
            {
                continue;
            }
            const auto subscription = std::find_if(
                reportEntries_.begin(), reportEntries_.end(),
                [&subscriptionName](const ReportEntry& candidate) {
                    return candidate.name == subscriptionName;
                });
            if (subscription != reportEntries_.end() &&
                (subscription->status == ReportStatus::Fail ||
                 subscription->status == ReportStatus::Skipped))
            {
                entry.status = ReportStatus::Skipped;
                if (entry.details.empty())
                {
                    entry.details = "Subscription was not established";
                }
            }
        }

        std::cout << "\n======================== Consolidated Test Report ========================" << std::endl;
        std::cout << "\tFirebolt Native Test App Version: " << PROJECT_VERSION << std::endl;
        std::cout << "\tFirebolt C++ Client Version: " << Firebolt::Version::String << std::endl;
        std::cout << "--------------------------------------------------------------------------" << std::endl;
        for (const auto& entry : reportEntries_)
        {
            const size_t separator = entry.name.find('.');
            const std::string module = separator == std::string::npos
                                           ? entry.name
                                           : entry.name.substr(0, separator);
            const std::string methodOrEvent = separator == std::string::npos
                                                   ? ""
                                                   : entry.name.substr(separator + 1);
            std::cout << module << " - " << methodOrEvent << " - "
                      << reportStatusName(entry.status);
            if (!entry.details.empty())
            {
                std::cout << " - " << entry.details;
            }
            std::cout << std::endl;
        }
        std::cout << "======================== Test Report Json ================================" << std::endl;

        Json summary = {
            {"total", static_cast<uint32_t>(reportEntries_.size())},
            {"passed", 0},
            {"failed", 0},
            {"skipped", 0},
            {"not_tested", 0}
        };
        Json results = Json::array();
        bool hasFailure = false;
        bool hasIncomplete = false;
        for (const auto& entry : reportEntries_)
        {
            const size_t separator = entry.name.find('.');
            const std::string module = separator == std::string::npos
                                           ? entry.name
                                           : entry.name.substr(0, separator);
            const std::string name = separator == std::string::npos
                                         ? ""
                                         : entry.name.substr(separator + 1);
            const std::string status = jsonStatusName(entry.status);
            const char* summaryKey = status == "pass" ? "passed" :
                                     status == "fail" ? "failed" :
                                     status == "skipped" ? "skipped" : "not_tested";
            summary[summaryKey] = summary[summaryKey].get<uint32_t>() + 1;
            hasFailure = hasFailure || entry.status == ReportStatus::Fail;
            hasIncomplete = hasIncomplete || entry.status == ReportStatus::Skipped ||
                            entry.status == ReportStatus::NotTested;

            Json result = {
                {"module", module},
                {"name", name},
                {"kind", entry.isEvent ? "event" : "method"},
                {"status", status}
            };
            if (!entry.details.empty())
            {
                result["details"] = entry.details;
            }
            results.push_back(std::move(result));
        }

        const std::string generatedAt = utcTimestamp();
        const Json report = {
            {"schema_version", "1.0.0"},
            {"report_type", "firebolt-native-test-report"},
            {"generated_at", generatedAt},
            {"application", {
                {"name", "firebolt-test-app"},
                {"version", PROJECT_VERSION},
                {"cpp_client_version", Firebolt::Version::String}
            }},
            {"summary", summary},
            {"overall_status", hasFailure ? "fail" : (hasIncomplete ? "incomplete" : "pass")},
            {"results", results}
        };

        // Print the report to the console for convenience.
        std::cout << report.dump(2) << std::endl;

        // Create the JSON test report file at the specified path.
        const char* configuredPath = std::getenv("FIREBOLT_TEST_REPORT_PATH");
        std::string reportPath = "/tmp/firebolt-test-report.json";
        if (configuredPath && configuredPath[0] != '\0')
        {
            const std::string configuredName(configuredPath);
            const bool invalidName = configuredName.find("..") != std::string::npos ||
                                     configuredName.find('/') != std::string::npos ||
                                     configuredName.find('\\') != std::string::npos;
            if (invalidName)
            {
                WARN("Ignoring unsafe FIREBOLT_TEST_REPORT_PATH value; using default report path");
            }
            else
            {
                reportPath = "/tmp/" + configuredName;
            }
        }
        std::ofstream reportFile(reportPath, std::ios::trunc);
        if (!reportFile)
        {
            WARN("Failed to open JSON test report path: {}", reportPath);
            return;
        }
        reportFile << report.dump(2) << std::endl;
        if (!reportFile)
        {
            WARN("Failed while writing JSON test report: {}", reportPath);
            return;
        }
        INFO("JSON test report written to {}", reportPath);
        std::cout << "======================== End Test Report ================================" << std::endl;
    }

    /**
     * Get all recorded validation failures.
     * @return Vector of validation failure descriptions.
     */
    std::vector<std::string> getValidationFailures() const
    {
        std::lock_guard<std::mutex> lock(mtx);
        INFO("Progress: {}/{} => {:.2f}%, failDetected={}", count, total, currentPercentage, this->failDetected);
        return validationFailures_;
    }
};

namespace {
constexpr uint32_t kEscKeyCode = 1;
constexpr uint32_t kBackspaceKeyCode = 14;
std::atomic<bool> gGlExitKeyRequested{ false };

void handleGlKeycode(const GlKeyEvent& keyEvent)
{
    if (keyEvent.hasUtf32 && keyEvent.utf32 >= 0x20 && keyEvent.utf32 <= 0x7E) {
        INFO("GL key received: '{}' (utf32={}), evdev={}", static_cast<char>(keyEvent.utf32), keyEvent.utf32, keyEvent.evdevKeycode);
    } else if (keyEvent.hasUtf32) {
        INFO("GL key received: utf32={}, evdev={}", keyEvent.utf32, keyEvent.evdevKeycode);
    } else {
        INFO("GL keycode received: evdev={}", keyEvent.evdevKeycode);
    }

    if (kEscKeyCode == keyEvent.evdevKeycode || kBackspaceKeyCode == keyEvent.evdevKeycode) {
        gGlExitKeyRequested.store(true, std::memory_order_release);
    }
}
} // namespace

static const char* lifecycleStateStr(Firebolt::Lifecycle::LifecycleState& state)
{
    using namespace Firebolt::Lifecycle;
    switch (state)
    {
        case LifecycleState::INITIALIZING: return "INITIALIZING";
        case LifecycleState::ACTIVE:       return "ACTIVE";
        case LifecycleState::PAUSED:       return "PAUSED";
        case LifecycleState::SUSPENDED:    return "SUSPENDED";
        case LifecycleState::HIBERNATED:   return "HIBERNATED";
        case LifecycleState::TERMINATING:  return "TERMINATING";
        default:                           return "UNKNOWN";
    }
}

// ---------------------------------------------------------------------------
// LifeCycleState to AppState mapping
// ---------------------------------------------------------------------------
#define APP_STATE_LIST(X) \
    X(INITIALIZING_TO_SUSPEND) \
    X(INITIALIZING_TO_PAUSED) \
    X(PAUSED_TO_ACTIVE) \
    X(ACTIVE_TO_PAUSED) \
    X(PAUSED_TO_SUSPENDED) \
    X(SUSPENDED_TO_PAUSED) \
    X(SUSPENDED_TO_HIBERNATED) \
    X(HIBERNATED_TO_SUSPENDED) \
    X(ACTIVE_TO_TERMINATING) \
    X(PAUSED_TO_TERMINATING) \
    X(SUSPENDED_TO_TERMINATING) \
    X(UNKNOWN_STATE)

#define GENERATE_ENUM(ENUM) ENUM,
enum class AppState : uint8_t {
    APP_STATE_LIST(GENERATE_ENUM)
};
#undef GENERATE_ENUM

constexpr AppState getAppStateFromLifeCycleEvent(const Firebolt::Lifecycle::StateChange& stateChange) noexcept
{
    using LC = Firebolt::Lifecycle::LifecycleState;

    // Deduce the fastest, safest integer key type based on the target architecture pointer size
    using KeyType = std::conditional_t<sizeof(void*) == 8, uint64_t, uint32_t>;
    constexpr size_t shift_bits = (sizeof(KeyType) == 8) ? 32 : 16;

    constexpr auto unique_key = [](LC oldS, LC newS) constexpr -> KeyType {
        // Masking with 0xFFFF protects 32-bit builds from unexpected external enum values > 65535
        if constexpr (sizeof(KeyType) == 4) {
            return ((static_cast<uint32_t>(oldS) & 0xFFFF) << shift_bits) | (static_cast<uint32_t>(newS) & 0xFFFF);
        } else {
            return (static_cast<uint64_t>(oldS) << shift_bits) | static_cast<uint64_t>(newS);
        }
    };

    switch (unique_key(stateChange.oldState, stateChange.newState)) {
        case unique_key(LC::INITIALIZING, LC::SUSPENDED):   return AppState::INITIALIZING_TO_SUSPEND;
        case unique_key(LC::INITIALIZING, LC::PAUSED):      return AppState::INITIALIZING_TO_PAUSED;
        case unique_key(LC::PAUSED,       LC::ACTIVE):      return AppState::PAUSED_TO_ACTIVE;
        case unique_key(LC::ACTIVE,       LC::PAUSED):      return AppState::ACTIVE_TO_PAUSED;
        case unique_key(LC::PAUSED,       LC::SUSPENDED):   return AppState::PAUSED_TO_SUSPENDED;
        case unique_key(LC::SUSPENDED,    LC::PAUSED):      return AppState::SUSPENDED_TO_PAUSED;
        case unique_key(LC::SUSPENDED,    LC::HIBERNATED):  return AppState::SUSPENDED_TO_HIBERNATED;
        case unique_key(LC::HIBERNATED,   LC::SUSPENDED):   return AppState::HIBERNATED_TO_SUSPENDED;
        case unique_key(LC::ACTIVE,       LC::TERMINATING): return AppState::ACTIVE_TO_TERMINATING;
        case unique_key(LC::PAUSED,       LC::TERMINATING): return AppState::PAUSED_TO_TERMINATING;
        case unique_key(LC::SUSPENDED,    LC::TERMINATING): return AppState::SUSPENDED_TO_TERMINATING;
        default:                                            return AppState::UNKNOWN_STATE;
    }
}

constexpr std::string_view to_string(AppState state) noexcept
{
    #define GENERATE_STRING(STRING) #STRING,
    constexpr std::array state_strings{
        APP_STATE_LIST(GENERATE_STRING)
    };
    #undef GENERATE_STRING

    const auto idx = static_cast<size_t>(state);

    if (idx >= state_strings.size()) {
        return "UNKNOWN_STATE";
    }
    return state_strings[idx];
}

// Overloaded Stream Operator for Printing
inline std::ostream& operator<<(std::ostream& os, AppState state)
{
    return os << to_string(state);
}

// ---------------------------------------------------------------------------
// buildModuleList – registers all test modules
//
// version: Firebolt version to filter modules by.
//   FIREBOLT_VERSION_8:   Firebolt 8 base modules only (excludes all Firebolt 9 modules)
//   FIREBOLT_VERSION_9:   Firebolt 8 base modules + Firebolt 9 modules (default)
//   FIREBOLT_VERSION_ALL: All modules across all Firebolt versions
// ---------------------------------------------------------------------------
static std::vector<std::unique_ptr<TestModuleBase>> buildModuleList(fireboltVersion version,
                                                                    DeviceProfile profile)
{
    std::vector<std::unique_ptr<TestModuleBase>> modules;

    auto addModule = [&modules](const char* moduleName, auto&& factory) {
        modules.emplace_back(factory());
        INFO("TMT: constructed module {}", moduleName);
    };

    // Base API modules (Firebolt 8 and later)
    if (version >= FIREBOLT_VERSION_8)
    {
        addModule("Accessibility", []() { return std::make_unique<AccessibilityTest>(); });
        addModule("Advertising", []() { return std::make_unique<AdvertisingTest>(); });
        addModule("Device", [version, profile]() { return std::make_unique<DeviceTest>(version, profile); });
        addModule("Discovery", []() { return std::make_unique<DiscoveryTest>(); });
        addModule("Display", [version, profile]() { return std::make_unique<DisplayTest>(version, profile); });
#if 0 // This app is running as Firebolt App.
        addModule("Lifecycle", []() { return std::make_unique<LifecycleTest>(); });
#endif
        addModule("Localization", [version]() { return std::make_unique<LocalizationTest>(version); });
        addModule("Metrics", []() { return std::make_unique<MetricsTest>(); });
        addModule("Network", []() { return std::make_unique<NetworkTest>(); });
        addModule("Presentation", []() { return std::make_unique<PresentationTest>(); });
        addModule("TextToSpeech", []() { return std::make_unique<TextToSpeechTest>(); });
    }

    // Firebolt 9 modules (Actions/Intents)
    if (version >= FIREBOLT_VERSION_9)
    {
        addModule("Actions", []() { return std::make_unique<ActionsTest>(); });
        addModule("Audio", [profile]() { return std::make_unique<AudioTest>(profile); });
        addModule("SpeechSynthesis", []() { return std::make_unique<SpeechSynthesisTest>(); });
        addModule("Stats", []() { return std::make_unique<StatsTest>(); });
        addModule("VideoOutput", [profile]() { return std::make_unique<VideoOutputTest>(FIREBOLT_VERSION_ALL, profile); });
    }

    INFO("TMT: module list build complete, total modules={}", modules.size());

    return modules;
}

/**
 * @brief Runs every method of every module sequentially in auto mode.
 *        Deferred unsubscribe/unsubscribeAll methods are skipped until the end.
 * @param modules The list of test modules to run.
 * @param progressController The progress controller to track progress.
 */
static void runAutoModeDeferredUnsubscribeCleanup(std::vector<std::unique_ptr<TestModuleBase>>& modules,
                                                  ProgressController& progressController)
{
    static bool autoDeferredCleanupDone = false;
    if (autoDeferredCleanupDone) {
        INFO("TMT: auto mode deferred cleanup already done, skipping.");
        return;
    }
    const auto isDeferredCleanupMethod = [](const std::string& methodName) {
        static constexpr const char* kUnsubscribeSuffix = ".unsubscribe";
        static constexpr const char* kUnsubscribeAllSuffix = ".unsubscribeAll";
        const size_t methodLen = methodName.size();
        const size_t unsubscribeLen = std::strlen(kUnsubscribeSuffix);
        const size_t unsubscribeAllLen = std::strlen(kUnsubscribeAllSuffix);
        return (methodLen >= unsubscribeLen &&
                methodName.compare(methodLen - unsubscribeLen, unsubscribeLen, kUnsubscribeSuffix) == 0) ||
               (methodLen >= unsubscribeAllLen &&
                methodName.compare(methodLen - unsubscribeAllLen, unsubscribeAllLen, kUnsubscribeAllSuffix) == 0);
    };

    std::cout << "\n=== Auto Mode Deferred Unsubscribe Cleanup ===" << std::endl;
    for (auto& mod : modules)
    {
        for (const auto& m : mod->methods())
        {
            if (!isDeferredCleanupMethod(m))
            {
                continue;
            }
            std::cout << "--- " << m << " ---" << std::endl;
            progressController.beginReportTest(m);
            mod->runMethod(m);
            progressController.endReportTest();
        }
    }
    //Print the failures if any
    auto validationFailures = progressController.getValidationFailures();
    if (!validationFailures.empty()) {
        std::cout << "\n=== Detected Validation Failure Snapshots ===" << std::endl;
        for (const auto& failure : validationFailures) {
            std::cout << " - " << failure << std::endl;
        }
    }
    autoDeferredCleanupDone = true;

    progressController.addDisplayStatus("Finished, press EXIT trigger key to End.");
}

/**
 * @brief Runs every method of every module sequentially in auto mode.
 *        Deferred unsubscribe/unsubscribeAll methods are skipped until the end.
 * @param modules The list of test modules to run.
 * @param progressController The progress controller to track progress.
 * @param thunderClient The ThunderWSJRPC client for simulating test modules through Thunder calls.
 * @param exitRequested Atomic flag to signal exit request.
 */
static void runAutoMode(std::vector<std::unique_ptr<TestModuleBase>>& modules,
                        ProgressController& progressController,
                        ThunderWSJRPC& thunderClient,
                        std::atomic<bool>& exitRequested)
{
    progressController.addDisplayStatus("Starting Module based tests.");
    const auto isDeferredCleanupMethod = [](const std::string& methodName) {
        static constexpr const char* kUnsubscribeSuffix = ".unsubscribe";
        static constexpr const char* kUnsubscribeAllSuffix = ".unsubscribeAll";
        const size_t methodLen = methodName.size();
        const size_t unsubscribeLen = std::strlen(kUnsubscribeSuffix);
        const size_t unsubscribeAllLen = std::strlen(kUnsubscribeAllSuffix);
        return (methodLen >= unsubscribeLen &&
                methodName.compare(methodLen - unsubscribeLen, unsubscribeLen, kUnsubscribeSuffix) == 0) ||
               (methodLen >= unsubscribeAllLen &&
                methodName.compare(methodLen - unsubscribeAllLen, unsubscribeAllLen, kUnsubscribeAllSuffix) == 0);
    };

    for (const auto& mod : modules)
    {
        for (const auto& method : mod->methods())
        {
            progressController.registerReportTest(method);
            static constexpr std::string_view kSubscribeSuffix = ".subscribe";
            if (method.size() >= kSubscribeSuffix.size() &&
                method.compare(method.size() - kSubscribeSuffix.size(),
                               kSubscribeSuffix.size(), kSubscribeSuffix) == 0)
            {
                progressController.registerReportTest(
                    method.substr(0, method.size() - kSubscribeSuffix.size()), true);
            }
        }
    }

    bool interrupted = false;
    for (auto& mod : modules)
    {
        const std::string& modName = mod->name();
        std::cout << "\n=== Module: " << modName << " ===" << std::endl;
        using namespace std::chrono_literals;
        constexpr auto kSleepDefault = 200ms;
        const auto kSleepExtended    = 2s;
        // Speech related test requires extended sleep of 2s to simulate the steps.
        const bool moduleNeedsExtendedSleep = ("TextToSpeech" == modName || "SpeechSynthesis" == modName);
        const auto modDefaultSleep = moduleNeedsExtendedSleep ? kSleepExtended : kSleepDefault;

        for (const auto& m : mod->methods())
        {
            if (exitRequested.load(std::memory_order_acquire)) {
                INFO("TMT: exit requested, stopping auto mode execution.");
                interrupted = true;
                break;
            }
            if (isDeferredCleanupMethod(m))
            {
                // In auto mode, defer unsubscribe/unsubscribeAll until app shutdown phase.
                continue;
            }
            std::cout << "--- " << m << " ---" << std::endl;
            progressController.beginReportTest(m);
            mod->runMethod(m);
            progressController.endReportTest();
            const auto currentSleep = (m.find("subscribe") != std::string::npos) ? kSleepDefault : modDefaultSleep;
            std::this_thread::sleep_for(currentSleep);
        }
        if (interrupted)
        {
            break;
        }
    }
    // Simulate TestModules through thunder calls.
    if (!interrupted && !thunderClient.get_uri().empty()) {
        const DeviceProfile profile = parseDeviceProfile(std::getenv("PROFILE"));
        const bool isStb = profile != DeviceProfile::Tv;
        INFO("Detected device profile from PROFILE: {}, isStb={}",
             deviceProfileToString(profile), isStb);
        INFO("Starting Thunder tests with URI: {}", thunderClient.get_uri());
        progressController.addDisplayStatus("Starting Thunder based tests.");
        std::this_thread::sleep_for(std::chrono::seconds(5));
        thunderClient.start_thunder_tests(exitRequested, isStb);
    } else if (!interrupted) {
        INFO("Thunder client URI is empty - skipping Thunder tests. THUNDER_ACCESS env var must be set.");
    }
    // Trigger auto mode deferred cleanup after all other methods have been executed.
    runAutoModeDeferredUnsubscribeCleanup(modules, progressController);
    progressController.printTestReport();
}

/**
 * @brief Initializes the GL context using the GlApp class and return its instance.
 * @param width The width of the GL context.
 * @param height The height of the GL context.
 * @param fontPath The path to the font file to be used in the GL context.
 * @param pattern The background pattern mode for the GL context.
 * @return GlApp instance if initialization is successful, nullptr otherwise.
 */
static std::unique_ptr<GlApp> initGlApp(int width,
                                        int height,
                                        const std::string& fontPath,
                                        BackgroundPatternMode pattern,
                                        const char* waylandDisplay)
{
    auto glApp = std::make_unique<GlApp>(width, height, fontPath, pattern);
    if (!glApp->init(waylandDisplay))
    {
        FATAL("Failed to initialize GL context.");
        return nullptr;
    }
    return glApp;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(void)
{
    std::cout << "Firebolt Test App v" << PROJECT_VERSION << std::endl;

    auto& appConfig = GetAppConfig();
    // No longer supports interactive mode, so always set autoRun to true.
    appConfig.autoRun = true;

    Firebolt::LogLevel         logLevel = Firebolt::LogLevel::Notice;

    // -----------------------------------------------------------------------
    // Resolve firebolt endpoint URL
    // -----------------------------------------------------------------------
    const char* envUrl = std::getenv("FIREBOLT_ENDPOINT");
    std::string url = envUrl ? envUrl : "";
    if (url.empty())
    {
        FATAL("No Firebolt endpoint URL specified. Use --url, or set FIREBOLT_ENDPOINT environment variable.");
        return 1;
    }
    std::cout << "Using Firebolt endpoint: " << url << std::endl;

    // -----------------------------------------------------------------------
    // Connect to Firebolt
    // -----------------------------------------------------------------------
    Firebolt::Config config;
    config.wsUrl       = url;
    config.waitTime_ms = 1000;
    config.log.level   = logLevel;

    struct ConnectionState
    {
        std::promise<bool> promise;
        std::once_flag     once;
    };

    auto connState  = std::make_shared<ConnectionState>();
    auto connFuture = connState->promise.get_future();

    Firebolt::Error connectErr = Firebolt::IFireboltAccessor::Instance().Connect(
        config,
        [connState](const bool connected, const Firebolt::Error error)
        {
            std::cout << "Connection status changed: connected="
                      << std::boolalpha << connected
                      << "  error=" << static_cast<int>(error) << std::endl;
            // Signal the initial connection result exactly once.
            std::call_once(connState->once, [&] {
                connState->promise.set_value(connected);
            });
        });

    if (connectErr != Firebolt::Error::None)
    {
        FATAL("Failed to initiate Firebolt connection: error code {}", static_cast<int>(connectErr));
        return 1;
    }

    if (connFuture.wait_for(std::chrono::seconds(2)) == std::future_status::timeout)
    {
        FATAL("Timed out waiting for Firebolt connection.");
        Firebolt::IFireboltAccessor::Instance().Disconnect();
        return 1;
    }

    if (!connFuture.get())
    {
        FATAL("Failed to connect to Firebolt endpoint.");
        Firebolt::IFireboltAccessor::Instance().Disconnect();
        return 1;
    }

    INFO("Connected to Firebolt.");

    // --------------------------- GL App Lifecycle -------------------------------
    ProgressController PC;
    ThunderWSJRPC thunderClient;

    // Initialize Thunder client URI from environment variable
    if (const char* thunderAccess = std::getenv("THUNDER_ACCESS")) {
        std::string access_str(thunderAccess);
        std::string thunder_uri = "ws://" + access_str + "/jsonrpc";
        thunderClient.set_uri(thunder_uri);
        INFO("Thunder client URI configured: {}", thunderClient.get_uri());
    } else {
        INFO("THUNDER_ACCESS environment variable not set - Thunder tests will be skipped");
    }

    BackgroundPatternMode glAppPattern = PATTERN_NONE;
    int glAppWidth = 1920, glAppHeight = 1080;

    std::atomic<bool> exitRequested{ false };
    std::atomic<bool> autoDeferredCleanupAllowed{ false };
    std::mutex appStateQueueMutex;
    std::deque<AppState> pendingAppStates;
    AppState currentAppState{AppState::UNKNOWN_STATE};

    // GLApp context
    std::unique_ptr<GlApp> glApp = nullptr;
    std::mutex glAppMutex;
    std::thread glAppRunThread;
    std::thread glAppProgressUpdateThread;
    bool glRunThreadStarted = false;
    Firebolt::SubscriptionId lifecycleSubId = 0;
    std::atomic<bool> sawLifecycleTerminating{ false };

    if (const char* w = std::getenv("WIDTH"))  try { glAppWidth = std::stoi(w); } catch (...) {}
    if (const char* h = std::getenv("HEIGHT")) try { glAppHeight = std::stoi(h); } catch (...) {}

    if (const char* pm = std::getenv("PATTERN_MODE")) {
        if (std::strcmp(pm, "GRID") == 0) glAppPattern = PATTERN_GRID;
        else if (std::strcmp(pm, "DOT") == 0) glAppPattern = PATTERN_DOT;
    }

    const char* waylandDisp = std::getenv("WAYLAND_DISPLAY");
    std::string fontFile = std::string(APP_FONT_DIR) + "LiberationSans-Bold.ttf";
    if (access(fontFile.c_str(), F_OK | R_OK) != 0) {
        FATAL("Font file not found or not readable at " + fontFile);
        return 1;
    }

    auto stopGlApp = [&]() {
        // Signal close under the lock so the raw pointer is never used after glApp is reset.
        {
            std::lock_guard<std::mutex> lock(glAppMutex);
            if (glApp != nullptr) {
                glApp->close();
            }
        }

        if (glAppRunThread.joinable()) {
            glAppRunThread.join();
        }

        {
            std::lock_guard<std::mutex> lock(glAppMutex);
            if (glApp != nullptr) {
                glApp->deinit();
                glApp.reset();
            }
            glRunThreadStarted = false;
        }
    };

    auto ensureGlAppInitialized = [&]() -> bool {
        std::lock_guard<std::mutex> lock(glAppMutex);
        if (glApp != nullptr) {
            return true;
        }

        glApp = initGlApp(glAppWidth, glAppHeight, fontFile, glAppPattern, waylandDisp);
        if (glApp == nullptr) {
            return false;
        }

        return glApp->registerKeycodeCallback(&handleGlKeycode);
    };

    auto ensureGlRunThreadStarted = [&]() {
        std::lock_guard<std::mutex> lock(glAppMutex);
        if (glApp == nullptr) {
            return false;
        }

        if (glRunThreadStarted) {
            return true;
        }

        GlApp* glAppPtr = glApp.get();
        glAppRunThread = std::thread([glAppPtr]() {
            INFO("Starting GL render thread.");
            glAppPtr->run();
            INFO("GL render thread exited.");
        });

        // Keep a single progress thread for the process lifetime; it safely no-ops while glApp is null.
        if (!glAppProgressUpdateThread.joinable()) {
            glAppProgressUpdateThread = std::thread([&glApp, &glAppMutex, &exitRequested, &PC]() {
                float progressPercentage = 0.0f;
                bool failDetected = false;
                INFO("Starting GL progress update thread.");
                while (!exitRequested.load(std::memory_order_acquire)) {
                    progressPercentage = PC.wait_for_percentage_change(failDetected);
                    if (gGlExitKeyRequested.load(std::memory_order_acquire) ||
                        exitRequested.load(std::memory_order_acquire)) {
                        break;
                    }

                    std::lock_guard<std::mutex> lock(glAppMutex);
                    if (GlApp* app = glApp.get(); app != nullptr) {
                        // do not call updateProgress() if progressPercentage is -1.0f, which indicates shutdown.
                        if (0.0f <= progressPercentage) {
                            app->updateProgress(progressPercentage, failDetected);
                            app->updateStatuses(PC.displayStatuses());
                        }
                    }
                }
                INFO("GL progress update thread exited; Last progress percentage={}", progressPercentage);
            });
        }
        glRunThreadStarted = true;
        return true;
    };

    // ------------------------- Firebolt Test Modules ----------------------------
    std::thread runTestModulesThread;

    auto startRunTestModules = [&]() {
        if (!appConfig.autoRun || runTestModulesThread.joinable()) {
            return;
        }

        runTestModulesThread = std::thread([&PC,
                                          &appConfig,
                                          &thunderClient,
                                          &exitRequested,
                                          &autoDeferredCleanupAllowed]() {
            // Register the progress controller so test modules can report progress
            SetTestProgressTracker(&PC);

            INFO("TMT: building module list for Firebolt version {}", static_cast<int>(appConfig.fireboltVersion));
            const DeviceProfile profile = parseDeviceProfile(std::getenv("PROFILE"));
            INFO("TMT: device profile = {}", deviceProfileToString(profile));
            auto testModules = buildModuleList(appConfig.fireboltVersion, profile);
            int totalSteps = 0;
            int eventCount = 0;
            for (const auto& mod : testModules) {
                totalSteps += static_cast<int>(mod->methodCount());
                eventCount += static_cast<int>(mod->methodCountContaining(".subscribe"));
            }
            DBG("TMT: total steps = {}, total event subscriptions = {}", totalSteps, eventCount);
            PC.set_total(totalSteps + eventCount);

            INFO("TMT: running auto mode, total steps = {}", totalSteps);
            runAutoMode(testModules, PC, thunderClient, exitRequested);
            INFO("TMT: auto mode completed, waiting for exit request to run deferred cleanup.");
            while (!exitRequested.load(std::memory_order_acquire) &&
                   !autoDeferredCleanupAllowed.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            INFO("TMT: running auto mode deferred cleanup.");
            runAutoModeDeferredUnsubscribeCleanup(testModules, PC);

            // Unregister the tracker on exit
            SetTestProgressTracker(nullptr);
        });
    };

    // ------------------------- App Lifecycle Subscription -------------------
    auto subscriptionResult = Firebolt::IFireboltAccessor::Instance()
                                  .LifecycleInterface()
                                  .subscribeOnStateChanged([&](const std::vector<Firebolt::Lifecycle::StateChange>& changes) {
                                      for (const auto& change : changes) {
                                          std::lock_guard<std::mutex> lock(appStateQueueMutex);
                                          pendingAppStates.push_back(getAppStateFromLifeCycleEvent(change));
                                      }
                                  });

    if (!subscriptionResult) {
        FATAL("Failed to subscribe to lifecycle state changes.");
        Firebolt::IFireboltAccessor::Instance().Disconnect();
        return 1;
    }

    lifecycleSubId = *subscriptionResult;

    while (!exitRequested.load(std::memory_order_acquire)) {
        AppState newAppState = AppState::UNKNOWN_STATE;
        bool hasPendingState = false;
        {
            std::lock_guard<std::mutex> lock(appStateQueueMutex);
            if (!pendingAppStates.empty()) {
                newAppState = pendingAppStates.front();
                pendingAppStates.pop_front();
                hasPendingState = true;
            }
        }

        if (hasPendingState && newAppState != currentAppState) {
            DBG("Lifecycle derived state change requested: {} -> {}", to_string(currentAppState), to_string(newAppState));
            auto lifecycleState = Firebolt::IFireboltAccessor::Instance().LifecycleInterface().state();
            INFO("Query Response Lifecycle.state = {}, {}",
                    (lifecycleState ? static_cast<int>(*lifecycleState) : -1), lifecycleStateStr(*lifecycleState));
            switch (newAppState) {
                case AppState::INITIALIZING_TO_PAUSED:
                {
                    bool hasInternetAccess = PermissionTester::has_internet_access();
                    bool hasThunderAccess = false;
                    if (!thunderClient.get_uri().empty()) {
                        hasThunderAccess = PermissionTester::has_thunder_access(thunderClient);
                    }
                    INFO("Permissions: Internet = {}, Thunder = {}", hasInternetAccess, hasThunderAccess);

                    if (appConfig.fireboltVersion >= FIREBOLT_VERSION_9) {
                        auto intentResult = Firebolt::IFireboltAccessor::Instance().ActionsInterface().intent();
                        if (intentResult) {
                            try {
                                Json parsedIntent = Json::parse(intentResult->intent);
                                INFO("Available intent: {}, intentId: {}", parsedIntent.dump(), intentResult->intentId);
                            } catch (const std::exception& e) {
                                ERR("Failed to check intent: {}", e.what());
                            }
                        } else {
                            INFO("No intent is available.");
                        }
                    }

                    if (!ensureGlAppInitialized()) {
                        FATAL("Failed to initialize GL context.");
                        exitRequested.store(true, std::memory_order_release);
                    }
                    if (glApp != nullptr) {
                        if (!ensureGlRunThreadStarted()) {
                            WARN("Failed to start GL render thread during INITIALIZING_TO_PAUSED.");
                            exitRequested.store(true, std::memory_order_release);
                        }
                    }
                    currentAppState = newAppState;
                }
                break;
                case AppState::PAUSED_TO_ACTIVE:
                {
                    {
                        std::lock_guard<std::mutex> lock(glAppMutex);
                        if (glApp != nullptr) {
                            glApp->resume();
                        }
                    }
                    if (appConfig.autoRun) {
                        startRunTestModules();
                    }
                    currentAppState = newAppState;
                }
                break;
                case AppState::ACTIVE_TO_PAUSED:
                {
                    std::lock_guard<std::mutex> lock(glAppMutex);
                    if (glApp != nullptr) {
                        glApp->pause();
                    }
                    currentAppState = newAppState;
                }
                break;
                case AppState::PAUSED_TO_SUSPENDED:
                case AppState::SUSPENDED_TO_HIBERNATED:
                {
                    PC.wake_for_shutdown();
                    stopGlApp();
                    currentAppState = newAppState;
                }
                break;
                case AppState::ACTIVE_TO_TERMINATING:
                case AppState::PAUSED_TO_TERMINATING:
                case AppState::SUSPENDED_TO_TERMINATING:
                {
                    sawLifecycleTerminating.store(true, std::memory_order_release);
                    exitRequested.store(true, std::memory_order_release);
                    PC.wake_for_shutdown();
                    stopGlApp();
                    currentAppState = newAppState;
                }
                break;
                case AppState::SUSPENDED_TO_PAUSED:
                default:
                    WARN("Lifecycle state changed: {} without specific action.", to_string(newAppState));
                    currentAppState = newAppState;
                    break;
            }
        }

        if (gGlExitKeyRequested.load(std::memory_order_acquire)) {
            PC.wake_for_shutdown();
            stopGlApp();
            exitRequested.store(true, std::memory_order_release);
            continue;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    autoDeferredCleanupAllowed.store(true, std::memory_order_release);

    // Wait for the test modules thread to exit if it was started.
    if (runTestModulesThread.joinable()) {
        runTestModulesThread.join();
    }

    // Wait for the GL render thread to exit if it was started.
    if (glAppRunThread.joinable()) {
        glAppRunThread.join();
    }

    // Wait for the GL progress update thread to exit if it was started.
    if (glAppProgressUpdateThread.joinable()) {
        glAppProgressUpdateThread.join();
    }

    INFO("Exiting Firebolt Test App.");
    if (!sawLifecycleTerminating.load(std::memory_order_acquire)) {
        auto closeResult = Firebolt::IFireboltAccessor::Instance().LifecycleInterface().close(Firebolt::Lifecycle::CloseType::DEACTIVATE);
        if (!closeResult) {
            WARN("Lifecycle.close(DEACTIVATE) failed during shutdown.");
        }
    }

    if (lifecycleSubId != 0) {
        auto unsubscribeResult = Firebolt::IFireboltAccessor::Instance().LifecycleInterface().unsubscribe(lifecycleSubId);
        if (!unsubscribeResult) {
            WARN("Failed to unsubscribe lifecycle state change handler.");
        }
        lifecycleSubId = 0;
    }
    Firebolt::IFireboltAccessor::Instance().Disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    INFO("Exit complete.");

    return 0;
}
