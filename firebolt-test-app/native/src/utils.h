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

#pragma once

#include <cstdint>
#include <firebolt/types.h>
#include <firebolt/common_types.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#define TERM_ISATTY() (isatty(fileno(stdout)) != 0)

// ---------------------------------------------------------------------------
// ANSI color helpers – no-op when stdout is not a TTY
// ---------------------------------------------------------------------------
inline bool termSupportsColor()
{
    static const bool supportsColor = []() {
        if (!TERM_ISATTY())
        {
            return false;
        }
        const char* term = std::getenv("TERM");
        if (!term || std::string(term) == "dumb")
        {
            return false;
        }
        return true;
    }();
    return supportsColor;
}

std::string timepointToString(
    const std::chrono::system_clock::time_point& tp = std::chrono::system_clock::now());

namespace Color
{
    inline const char* green() { return termSupportsColor() ? "\033[0;32m" : ""; }
    inline const char* red()   { return termSupportsColor() ? "\033[0;31m" : ""; }
    inline const char* reset() { return termSupportsColor() ? "\033[0m"    : ""; }
}

inline const char* fireboltErrorCodeToString(int errorCode)
{
    switch (errorCode)
    {
        case -50100: return "Not supported";
        case -32600: return "Invalid request";
        case -32601: return "Method not found";
        case -32602: return "Invalid params";
        case -32603: return "Internal error";
        case -32000: return "Server error";
        default:
            if (errorCode <= -32000 && errorCode >= -32099)
            {
                return "Server error";
            }
            return "Unknown error";
    }
}

// ---------------------------------------------------------------------------
// Utility functions
// ---------------------------------------------------------------------------
std::string current_thread_string();


// ---------------------------------------------------------------------------
// Global test-run configuration
// ---------------------------------------------------------------------------
typedef enum fireboltVersion
{
    FIREBOLT_VERSION_8 = 8,
    FIREBOLT_VERSION_9 = 9,
    FIREBOLT_VERSION_ALL = 9 // Need to increment when new versions are added.
} fireboltVersion_t;

enum class DeviceProfile
{
    Unknown,
    Stb,
    Ott,
    Tv
};

DeviceProfile parseDeviceProfile(const char* profile);
const char* deviceProfileToString(DeviceProfile profile);
bool isExternalDisplayProfile(DeviceProfile profile);

struct AppConfig
{
    bool autoRun      = false; // skip interactive prompts, use defaults
    bool verbose      = false; // print extra diagnostic output
    fireboltVersion_t fireboltVersion = FIREBOLT_VERSION_ALL;
};

AppConfig& GetAppConfig();

enum class MenuInputAction
{
    Up,
    Down,
    Select,
    Back,
    Digit
};

struct MenuInputEvent
{
    MenuInputAction action = MenuInputAction::Select;
    int digit = -1;
    uint32_t rawKeyCode = 0;
};

void SetMenuInputBridgeEnabled(bool enabled);
bool IsMenuInputBridgeEnabled();
void PushMenuInputEvent(const MenuInputEvent& event);
void RequestEscExit();
bool ConsumeEscExitRequest();

// ---------------------------------------------------------------------------
// Console helpers
// ---------------------------------------------------------------------------

/// Print a numbered list and return the 0-based index the user chose,
/// or -1 if the user quit / EOF.
int chooseFromList(const std::vector<std::string>& options,
                   const std::string& prompt,
                   const std::string& quitLabel = "go back");

/// Read a parameter from the console (or return the default in auto mode).
std::string paramFromConsole(const std::string& name,
                              const std::string& defaultValue);

// ---------------------------------------------------------------------------
// Shared console-parsing utilities
// ---------------------------------------------------------------------------

inline std::string toLowerCopy(std::string s)
{
    const size_t start = s.find_first_not_of(" \t\n\r\f\v");
    if (start == std::string::npos)
        return "";

    const size_t end = s.find_last_not_of(" \t\n\r\f\v");
    s = s.substr(start, end - start + 1);

    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

const char* agePolicyToString(Firebolt::AgePolicy agePolicy);
Firebolt::AgePolicy parseAgePolicy(const std::string& s);
bool parseBool(const std::string& s);
double parseDoubleOrDefault(const std::string& input, double fallback, const char* fieldName);

// ---------------------------------------------------------------------------
// Global Progress/Failure Tracker Interface
// ---------------------------------------------------------------------------
/// Forward declaration and global accessor for progress tracking.
/// This allows test modules to report progress and failures without direct
/// dependency on the main application's ProgressController.
class ITestProgressTracker {
public:
    virtual ~ITestProgressTracker() = default;

    /// Report one step completed. Set failDetected=true if the step failed.
    virtual void reportStepCompleted(bool failDetected = false) = 0;
    virtual void reportStepSkipped(const std::string& details = {}) = 0;
    virtual void reportEventProgressCompleted(const std::string& eventName, bool failed = false) = 0;

    /// Report a validation failure detected in event handlers or callbacks.
    /// This flags a failure and should advance progress to avoid stalling auto-run on mismatches.
    virtual void reportValidationFailure(const std::string& details) = 0;

    virtual void beginReportTest(const std::string& testName) = 0;
    virtual void endReportTest() = 0;
    virtual void reportEventResult(const std::string& eventName, bool failed,
                                   const std::string& details = {}) = 0;
    virtual void reportEventSkipped(const std::string& eventName,
                                    const std::string& details = {}) = 0;
};

/// Get the global test progress tracker instance (set by main application).
/// Returns nullptr if no tracker is registered.
ITestProgressTracker* GetTestProgressTracker();

/// Register the global test progress tracker (called by main app before test execution).
void SetTestProgressTracker(ITestProgressTracker* tracker);

// ---------------------------------------------------------------------------
// Base class for every module test-wrapper
// ---------------------------------------------------------------------------
class TestModuleBase
{
public:
    explicit TestModuleBase(std::string name) : name_(std::move(name)) {}
    virtual ~TestModuleBase() = default;

    const std::string&              name()    const { return name_; }
    const std::vector<std::string>& methods() const { return methods_; }
    std::size_t methodCount() const { return methods_.size(); }
    std::size_t methodCountContaining(const std::string& token) const
    {
        std::size_t count = 0;
        for (const auto& method : methods_) {
            if (method.find(token) != std::string::npos) {
                ++count;
            }
        }
        return count;
    }

    std::vector<std::string> methodNamesContaining(const std::string& token) const
    {
        std::vector<std::string> matches;
        for (const auto& method : methods_) {
            if (method.find(token) != std::string::npos) {
                matches.push_back(method);
            }
        }
        return matches;
    }

    virtual void runMethod(const std::string& method) = 0;

protected:
    /// Print the result error code and return false when the call failed.
    /// Progress reporting is handled separately via reportStepCompletion()/reportEventValidationFailure().
    template <typename T>
    bool checkResult(const Firebolt::Result<T>& result, const std::string& label) const
    {
        const bool success = static_cast<bool>(result);

        if (success)
        {
            std::cout << Color::green() << "[OK]" << Color::reset()
                      << " " << label << std::endl;
        }
        else
        {
            const int errorCode = static_cast<int>(result.error());
            std::cerr << Color::red() << "[FAIL]" << Color::reset()
                      << " " << label
                      << " - error code: " << errorCode
                      << " (" << fireboltErrorCodeToString(errorCode) << ")"
                      << std::endl;
        }

        return success;
    }

    /// Helper to report step completion without logging a result.
    /// Use this for methods that don't return a Firebolt::Result (e.g., unsubscribeAll).
    void reportStepCompletion(bool failed = false) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            tracker->reportStepCompleted(failed);
        }
    }

    void reportStepSkip(const std::string& details) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            tracker->reportStepSkipped(details);
        }
    }

    void reportEventValidationSuccess(const std::string& eventName) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            tracker->reportEventResult(name_ + "." + eventName, false);
            tracker->reportEventProgressCompleted(name_ + "." + eventName, false);
        }
    }

    void reportEventSkip(const std::string& eventName, const std::string& details) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            tracker->reportEventSkipped(name_ + "." + eventName, details);
        }
    }

    void reportEventValidationQueryFailure(const std::string& eventName,
                                           const std::string& details) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            tracker->reportEventResult(name_ + "." + eventName, true, details);
            tracker->reportEventProgressCompleted(name_ + "." + eventName, true);
        }
    }

    /// Helper to report validation failures detected in event handlers or callbacks.
    /// Use this when an event handler detects a mismatch without incrementing progress.
    /// Example: event value doesn't match query response.
    void reportEventValidationFailure(const std::string& eventName, const std::string& details) const
    {
        if (ITestProgressTracker* tracker = GetTestProgressTracker(); tracker != nullptr) {
            const std::string fullEventName = name_ + "." + eventName;
            tracker->reportEventResult(fullEventName, true, details);
            tracker->reportEventProgressCompleted(fullEventName, true);
            tracker->reportValidationFailure(fullEventName + ": " + details);
        }
    }

    std::string              name_;
    std::vector<std::string> methods_;
};
