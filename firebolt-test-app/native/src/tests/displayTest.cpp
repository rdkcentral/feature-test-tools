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

#include "displayTest.h"

#include <firebolt/firebolt.h>
#include <iostream>
#include <optional>

using namespace Firebolt;

DisplayTest::DisplayTest(fireboltVersion version, DeviceProfile profile)
    : TestModuleBase("Display"), profile_(profile)
{
    if (version >= FIREBOLT_VERSION_9)
    {
        methods_.push_back("Display.onConnectedChanged.subscribe");
        methods_.push_back("Display.onConnectedChanged.unsubscribe");
        methods_.push_back("Display.unsubscribeAll");
        methods_.push_back("Display.connected");
    }
    methods_.push_back("Display.size");
    methods_.push_back("Display.maxResolution");
    methods_.push_back("Display.edid");
}

void DisplayTest::runMethod(const std::string& method)
{
    std::cout << "[Display] Running: " << method << std::endl;

    auto isDisplayConnected = []() -> std::optional<bool> {
        auto connected = IFireboltAccessor::Instance().DisplayInterface().connected();
        if (!connected)
        {
            return std::nullopt;
        }
        return *connected;
    };

    if ("Display.connected" == method)
    {
        auto r = IFireboltAccessor::Instance().DisplayInterface().connected();
        if (checkResult(r, method))
        {
            std::cout << "  connected: " << std::boolalpha << *r << std::endl;
            if (profile_ == DeviceProfile::Tv && !*r)
            {
                std::cout << "  [ERROR] TV profile must report Display.connected=true." << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        } else {
            reportStepCompletion(true);
        }
    }
    else if ("Display.onConnectedChanged.subscribe" == method)
    {
        if (0 != onConnectedChangedSubId_)
        {
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .DisplayInterface()
                    .subscribeOnConnectedChanged([this](bool connected) {
                        std::cout << "  [EVENT] onConnectedChanged: connected="
                                  << std::boolalpha << connected << std::endl;
                        auto r2 = IFireboltAccessor::Instance().DisplayInterface().connected();
                        if (checkResult(r2, "Query Display.connected"))
                        {
                            if (profile_ == DeviceProfile::Tv && !connected)
                            {
                                reportEventValidationFailure("onConnectedChanged",
                                                             "TV profile must report connected=true.");
                            }
                            else if (connected != *r2)
                            {
                                reportEventValidationFailure("onConnectedChanged",
                                                             "Mismatch event payload != query response.");
                            }
                            else
                            {
                                reportEventValidationSuccess("onConnectedChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationFailure("onConnectedChanged",
                                                         "Display.connected query failed.");
                        }
                    });
        if (checkResult(r, method))
        {
            onConnectedChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onConnectedChangedSubId_ << std::endl;
            reportStepCompletion();
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Display.onConnectedChanged.unsubscribe" == method)
    {
        if (0 == onConnectedChangedSubId_)
        {
            std::cout << "  [WARN] No active Display.onConnectedChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .DisplayInterface()
                    .unsubscribe(onConnectedChangedSubId_);
        if (checkResult(r, method))
        {
            onConnectedChangedSubId_ = 0;
            reportStepCompletion();
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Display.unsubscribeAll" == method)
    {
        IFireboltAccessor::Instance().DisplayInterface().unsubscribeAll();
        onConnectedChangedSubId_ = 0;
        std::cout << "  Unsubscribed from all Display events." << std::endl;
        reportStepCompletion();
    }
    else if ("Display.size" == method)
    {
        auto r = IFireboltAccessor::Instance().DisplayInterface().size();
        if (checkResult(r, method))
        {
            std::cout << "  size (mm): " << r->width << "x" << r->height << std::endl;
            const auto connected = isExternalDisplayProfile(profile_) ? isDisplayConnected() : std::nullopt;
            const bool invalid = (profile_ == DeviceProfile::Ott && (r->width != 0 || r->height != 0)) ||
                                 (connected.has_value() && !*connected && (r->width != 0 || r->height != 0));
            if (invalid)
            {
                std::cout << "  [ERROR] Display.size must be 0x0 for OTT/disconnected external display." << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Display.edid" == method)
    {
        auto r = IFireboltAccessor::Instance().DisplayInterface().edid();
        if (checkResult(r, method))
        {
            std::cout << "  EDID: " << *r << std::endl;
            const auto connected = isExternalDisplayProfile(profile_) ? isDisplayConnected() : std::nullopt;
            if (connected.has_value() && !*connected && !r->empty())
            {
                std::cout << "  [ERROR] Disconnected external display must report empty EDID." << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Display.maxResolution" == method)
    {
        auto r = IFireboltAccessor::Instance().DisplayInterface().maxResolution();
        if (checkResult(r, method))
        {
            std::cout << "  maxResolution: "
                      << r->width << "x" << r->height << std::endl;
            const auto connected = isExternalDisplayProfile(profile_) ? isDisplayConnected() : std::nullopt;
            if (connected.has_value() && !*connected && (r->width != 0 || r->height != 0))
            {
                std::cout << "  [ERROR] Disconnected external display must report maxResolution=0x0." << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else
    {
        std::cout << "  [WARN] Unknown method: " << method << std::endl;
    }
}
