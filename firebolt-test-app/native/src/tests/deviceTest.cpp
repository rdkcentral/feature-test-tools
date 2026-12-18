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

#include "deviceTest.h"

#include <firebolt/firebolt.h>
#include <iostream>
#include <ctime>
#include <string>

using namespace Firebolt;
using namespace Firebolt::Device;

DeviceTest::DeviceTest(fireboltVersion version, DeviceProfile profile)
    : TestModuleBase("Device"), profile_(profile)
{
    // Keep the event subscriptions at the top of the list so that they are run first in auto mode.
    // Auto mode will only execute the unsubscribe when teardown is triggered.
    methods_.push_back("Device.onHdrChanged.subscribe");
    methods_.push_back("Device.onHdrChanged.unsubscribe");
    if (version >= FIREBOLT_VERSION_9)
    {
        methods_.push_back("Device.onDolbyAtmosExperienceAvailableChanged.subscribe");
        methods_.push_back("Device.onDolbyAtmosExperienceAvailableChanged.unsubscribe");
        methods_.push_back("Device.onNameChanged.subscribe");
        methods_.push_back("Device.onNameChanged.unsubscribe");
    }
    methods_.push_back("Device.unsubscribeAll");
    if (version >= FIREBOLT_VERSION_9)
    {
        methods_.push_back("Device.deviceClass");
        methods_.push_back("Device.dolbyAtmosExperienceAvailable");
        methods_.push_back("Device.osName");
        methods_.push_back("Device.setOsName");
        methods_.push_back("Device.osVersion");
        methods_.push_back("Device.setOsVersion");
        methods_.push_back("Device.firmware");
        methods_.push_back("Device.name");
        methods_.push_back("Device.brandName");
    }
    methods_.push_back("Device.chipsetId");
    methods_.push_back("Device.hdr");
    methods_.push_back("Device.timeInActiveState");
    methods_.push_back("Device.uid");
    methods_.push_back("Device.uptime");
}

void DeviceTest::runMethod(const std::string& method)
{
    std::cout << "[Device] Running: " << method << std::endl;

    if ("Device.uid" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().uid();
        if (checkResult(r, method))
        {
            std::cout << "  uid: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.deviceClass" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().deviceClass();
        if (checkResult(r, method))
        {
            const char* classStr = "UNKNOWN";
            switch (*r)
            {
                case Firebolt::Device::DeviceClass::STB: classStr = "STB"; break;
                case Firebolt::Device::DeviceClass::OTT: classStr = "OTT"; break;
                case Firebolt::Device::DeviceClass::TV:  classStr = "TV";  break;
                default: break;
            }
            std::cout << "  deviceClass: " << classStr << std::endl;
            const bool profileMismatch =
                (profile_ == DeviceProfile::Stb && *r != Firebolt::Device::DeviceClass::STB) ||
                (profile_ == DeviceProfile::Ott && *r != Firebolt::Device::DeviceClass::OTT) ||
                (profile_ == DeviceProfile::Tv && *r != Firebolt::Device::DeviceClass::TV);
            if (profileMismatch)
            {
                std::cout << "  [ERROR] Device.deviceClass does not match PROFILE="
                          << deviceProfileToString(profile_) << std::endl;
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
    else if ("Device.uptime" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().uptime();
        if (checkResult(r, method))
        {
            std::cout << "  uptime (s): " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.timeInActiveState" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().timeInActiveState();
        if (checkResult(r, method))
        {
            std::cout << "  timeInActiveState (s): " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.chipsetId" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().chipsetId();
        if (checkResult(r, method))
        {
            std::cout << "  chipsetId: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.hdr" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().hdr();
        if (checkResult(r, method))
        {
            std::cout << std::boolalpha
                      << "  HDR10: " << r->hdr10
                      << ", HDR10+: " << r->hdr10Plus
                      << ", DolbyVision: " << r->dolbyVision
                      << ", HLG: " << r->hlg << std::endl;
            auto connected = IFireboltAccessor::Instance().DisplayInterface().connected();
            const bool invalidDisconnectedFallback =
                isExternalDisplayProfile(profile_) && connected && !*connected &&
                (r->hdr10 || r->hdr10Plus || r->dolbyVision || r->hlg);
            if (invalidDisconnectedFallback)
            {
                std::cout << "  [ERROR] Disconnected external display must report no HDR formats." << std::endl;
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
    else if ("Device.dolbyAtmosExperienceAvailable" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().dolbyAtmosExperienceAvailable();
        if (checkResult(r, method))
        {
            std::cout << "  dolbyAtmosExperienceAvailable: " << std::boolalpha << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.osName" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().osName();
        if (checkResult(r, method))
        {
            std::cout << "  osName: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.setOsName" == method)
    {
        // Make OS Name dynamic to test - append a timestamp
        std::string dynamicOsName = "RDKE Linux - " + std::to_string(std::time(nullptr));
        auto r = IFireboltAccessor::Instance().DeviceInterface().setOsName(dynamicOsName);
        if (checkResult(r, method))
        {
            std::cout << "  setOsName as '" << dynamicOsName << "' succeeded." << std::endl;
            // read back the value to confirm it was set correctly.
            auto r2 = IFireboltAccessor::Instance().DeviceInterface().osName();
            if (checkResult(r2, "Query Device.osName"))
            {
                if (dynamicOsName == *r2)
                {
                    std::cout << "  osName: " << *r2 << std::endl;
                    reportStepCompletion();
                }
                else
                {
                    std::cout << "  [ERROR] setOsName did not set the expected value." << std::endl;
                    reportEventValidationFailure("setOsName", "Mismatch set value != query response.");
                }
            } else {
                reportStepCompletion(true);
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.osVersion" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().osVersion();
        if (checkResult(r, method))
        {
            std::cout << "  osVersion: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.setOsVersion" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().setOsVersion("5.15.0");
        if (checkResult(r, method))
        {
            std::cout << "  setOsVersion succeeded." << std::endl;
            // read back the value to confirm it was set correctly.
            auto r2 = IFireboltAccessor::Instance().DeviceInterface().osVersion();
            if (checkResult(r2, "Query Device.osVersion"))
            {
                if ("5.15.0" == *r2)
                {
                    std::cout << "  osVersion: " << *r2 << std::endl;
                    reportStepCompletion();
                }
                else
                {
                    std::cout << "  [ERROR] setOsVersion did not set the expected value." << std::endl;
                    reportEventValidationFailure("setOsVersion", "Mismatch set value != query response.");
                }
            } else {
                reportStepCompletion(true);
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.firmware" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().firmware();
        if (checkResult(r, method))
        {
            std::cout << "  firmware: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.name" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().name();
        if (checkResult(r, method))
        {
            std::cout << "  name: " << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.brandName" == method)
    {
        auto r = IFireboltAccessor::Instance().DeviceInterface().brandName();
        if (checkResult(r, method))
        {
            std::cout << "  brandName: " << *r << std::endl;
            reportStepCompletion();
        } else {
            reportStepCompletion(true);
        }
    }
    else if ("Device.onNameChanged.subscribe" == method)
    {
        if (0 != onNameChangedSubId_)
        {
            // Already subscribed, drop to avoid duplicate subscriptions.
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .DeviceInterface()
                    .subscribeOnNameChanged([this](const std::string& name) {
                        std::cout << "  [EVENT] onNameChanged: " << name << std::endl;
                        auto r2 = IFireboltAccessor::Instance().DeviceInterface().name();
                        if (checkResult(r2, "Query Device.name"))
                        {
                            if (name != *r2)
                            {
                                std::cout << "  [ERROR] onNameChanged event value does not match query response." << std::endl;
                                reportEventValidationFailure("onNameChanged", "Mismatch event payload != query response.");
                            } else {
                                reportEventValidationSuccess("onNameChanged");
                                reportStepCompletion();
                            }
                        } else {
                            reportEventValidationFailure("onNameChanged", "Device.name query failed.");
                        }
                    });
        if (checkResult(r, method))
        {
            onNameChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onNameChangedSubId_ << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.onNameChanged.unsubscribe" == method)
    {
        if (0 == onNameChangedSubId_)
        {
            std::cout << "  [WARN] No active Device.onNameChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        std::cout << "  Unsubscribing ID: " << onNameChangedSubId_ << std::endl;
        auto r = IFireboltAccessor::Instance()
                     .DeviceInterface()
                     .unsubscribe(onNameChangedSubId_);
        if (checkResult(r, method))
        {
            onNameChangedSubId_ = 0;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.onHdrChanged.subscribe" == method)
    {
        if (0 != onHdrChangedSubId_)
        {
            // Already subscribed, drop to avoid duplicate subscriptions.
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .DeviceInterface()
                    .subscribeOnHdrChanged([this](const HDRFormat& fmt) {
                        std::cout << std::boolalpha
                                  << "  [EVENT] onHdrChanged:"
                                  << " HDR10: " << fmt.hdr10
                                  << ", HDR10+: " << fmt.hdr10Plus
                                  << ", DolbyVision: " << fmt.dolbyVision
                                  << ", HLG: " << fmt.hlg
                                  << std::endl;
                        // Invoke related method to confirm what is the current state of HDR.
                        auto r2 = IFireboltAccessor::Instance()
                                        .DeviceInterface()
                                        .hdr();
                        if (checkResult(r2, "Query Device.hdr"))
                        {
                            std::cout << std::boolalpha
                                      << "  HDR10: " << r2->hdr10
                                      << ", HDR10+: " << r2->hdr10Plus
                                      << ", DolbyVision: " << r2->dolbyVision
                                      << ", HLG: " << r2->hlg
                                      << std::endl;
                            auto connected = IFireboltAccessor::Instance().DisplayInterface().connected();
                            const bool invalidDisconnectedFallback =
                                isExternalDisplayProfile(profile_) && connected && !*connected &&
                                (fmt.hdr10 || fmt.hdr10Plus || fmt.dolbyVision || fmt.hlg);
                            if (fmt.hdr10 != r2->hdr10 ||
                                fmt.hdr10Plus != r2->hdr10Plus ||
                                fmt.dolbyVision != r2->dolbyVision ||
                                fmt.hlg != r2->hlg)
                            {
                                std::cout << "  [ERROR] onHdrChanged event value does not match query response." << std::endl;
                                reportEventValidationFailure("onHdrChanged", "Mismatch event payload != query response.");
                            }
                            else if (invalidDisconnectedFallback)
                            {
                                reportEventValidationFailure("onHdrChanged",
                                                             "Disconnected external display reported HDR formats.");
                            }
                            else {
                                reportEventValidationSuccess("onHdrChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationQueryFailure("onHdrChanged", "Device.hdr query failed.");
                        }
                    });
        if (checkResult(r, method))
        {
            onHdrChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onHdrChangedSubId_ << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.onHdrChanged.unsubscribe" == method)
    {
        if (0 == onHdrChangedSubId_)
        {
            std::cout << "  [WARN] No active Device.onHdrChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        std::cout << "  Unsubscribing ID: " << onHdrChangedSubId_ << std::endl;
        auto r = IFireboltAccessor::Instance()
                     .DeviceInterface()
                     .unsubscribe(onHdrChangedSubId_);
        if (checkResult(r, method))
        {
            onHdrChangedSubId_ = 0;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.onDolbyAtmosExperienceAvailableChanged.subscribe" == method)
    {
        if (0 != onDolbyAtmosExperienceAvailableChangedSubId_)
        {
            // Already subscribed, drop to avoid duplicate subscriptions.
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .DeviceInterface()
                    .subscribeOnDolbyAtmosExperienceAvailableChanged([this](bool available) {
                        std::cout << "  [EVENT] onDolbyAtmosExperienceAvailableChanged: available="
                                  << std::boolalpha << available << std::endl;
                        // Invoke related method to confirm what is the current state of Dolby Atmos Experience availability.
                        auto r2 = IFireboltAccessor::Instance()
                                        .DeviceInterface()
                                        .dolbyAtmosExperienceAvailable();
                        if (checkResult(r2, "Query Device.dolbyAtmosExperienceAvailable"))
                        {
                            std::cout << "  dolbyAtmosExperienceAvailable: " << std::boolalpha << *r2 << std::endl;
                            if (available != *r2)
                            {
                                std::cout << "  [ERROR] onDolbyAtmosExperienceAvailableChanged event value does not match query response." << std::endl;
                                reportEventValidationFailure("onDolbyAtmosExperienceAvailableChanged", "Mismatch event payload != query response.");
                            } else {
                                reportEventValidationSuccess("onDolbyAtmosExperienceAvailableChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationQueryFailure(
                                "onDolbyAtmosExperienceAvailableChanged",
                                "dolbyAtmosExperienceAvailable query failed.");
                        }
                    });
        if (checkResult(r, method))
        {
            onDolbyAtmosExperienceAvailableChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onDolbyAtmosExperienceAvailableChangedSubId_ << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.onDolbyAtmosExperienceAvailableChanged.unsubscribe" == method)
    {
        if (0 == onDolbyAtmosExperienceAvailableChangedSubId_)
        {
            std::cout << "  [WARN] No active Device.onDolbyAtmosExperienceAvailableChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        std::cout << "  Unsubscribing ID: " << onDolbyAtmosExperienceAvailableChangedSubId_ << std::endl;
        auto r = IFireboltAccessor::Instance()
                     .DeviceInterface()
                     .unsubscribe(onDolbyAtmosExperienceAvailableChangedSubId_);
        if (checkResult(r, method))
        {
            onDolbyAtmosExperienceAvailableChangedSubId_ = 0;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if ("Device.unsubscribeAll" == method)
    {
        IFireboltAccessor::Instance().DeviceInterface().unsubscribeAll();
        onHdrChangedSubId_ = 0;
        onDolbyAtmosExperienceAvailableChangedSubId_ = 0;
        onNameChangedSubId_ = 0;
        std::cout << "  Unsubscribed from all Device events." << std::endl;
        reportStepCompletion();
    }
    else
    {
        std::cout << "  [WARN] Unknown method: " << method << std::endl;
    }
}
