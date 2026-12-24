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

#include "audioTest.h"

#include <firebolt/firebolt.h>
#include <iostream>

using namespace Firebolt;

AudioTest::AudioTest(DeviceProfile profile)
    : TestModuleBase("Audio"), profile_(profile)
{
    methods_.push_back("Audio.onVolumeChanged.subscribe");
    methods_.push_back("Audio.onVolumeChanged.unsubscribe");
    methods_.push_back("Audio.onMuteChanged.subscribe");
    methods_.push_back("Audio.onMuteChanged.unsubscribe");
    methods_.push_back("Audio.unsubscribeAll");
    methods_.push_back("Audio.volume");
    methods_.push_back("Audio.mute");
}

void AudioTest::runMethod(const std::string& method)
{
    std::cout << "[Audio] Running: " << method << std::endl;

    if ("Audio.volume" == method)
    {
        auto r = IFireboltAccessor::Instance().AudioInterface().volume();
        if (!r && isExternalDisplayProfile(profile_) && static_cast<int>(r.error()) == -50120)
        {
            std::cout << "  [OK] Audio.volume: Wrong device class (-50120), expected for profile "
                      << deviceProfileToString(profile_) << std::endl;
            reportStepCompletion();
        }
        else if (checkResult(r, method))
        {
            std::cout << "  volume: " << *r << std::endl;
            if (isExternalDisplayProfile(profile_))
            {
                std::cout << "  [ERROR] Audio.volume unexpectedly succeeded for profile "
                          << deviceProfileToString(profile_) << std::endl;
                reportStepCompletion(true);
            }
            else if (*r > 100)
            {
                std::cout << "  [ERROR] Audio.volume is outside the range 0 to 100." << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.mute" == method)
    {
        auto r = IFireboltAccessor::Instance().AudioInterface().mute();
        if (!r && isExternalDisplayProfile(profile_) && static_cast<int>(r.error()) == -50120)
        {
            std::cout << "  [OK] Audio.mute: Wrong device class (-50120), expected for profile "
                      << deviceProfileToString(profile_) << std::endl;
            reportStepCompletion();
        }
        else if (checkResult(r, method))
        {
            std::cout << "  mute: " << std::boolalpha << *r << std::endl;
            if (isExternalDisplayProfile(profile_))
            {
                std::cout << "  [ERROR] Audio.mute unexpectedly succeeded for profile "
                          << deviceProfileToString(profile_) << std::endl;
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.onVolumeChanged.subscribe" == method)
    {
        if (0 != onVolumeChangedSubId_)
        {
            return;
        }

        onVolumeChangedRejected_ = false;
        auto r = IFireboltAccessor::Instance()
                    .AudioInterface()
                    .subscribeOnVolumeChanged([this](uint32_t volume) {
                        std::cout << "  [EVENT] onVolumeChanged: " << volume << std::endl;
                        auto r2 = IFireboltAccessor::Instance().AudioInterface().volume();
                        if (checkResult(r2, "Query Audio.volume"))
                        {
                            if (volume != *r2)
                            {
                                reportEventValidationFailure("onVolumeChanged",
                                                             "Mismatch event payload != query response.");
                            }
                            else
                            {
                                reportEventValidationSuccess("onVolumeChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationFailure("onVolumeChanged", "Audio.volume query failed.");
                        }
                    });
        if (!r && isExternalDisplayProfile(profile_) && static_cast<int>(r.error()) == -50120)
        {
            onVolumeChangedRejected_ = true;
            std::cout << "  [OK] " << method << ": Wrong device class (-50120), expected for profile "
                      << deviceProfileToString(profile_) << std::endl;
            reportEventSkip("onVolumeChanged", "Subscription rejected with expected Wrong device class (-50120)");
            reportStepCompletion();
        }
        else if (checkResult(r, method))
        {
            onVolumeChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onVolumeChangedSubId_ << std::endl;
            if (isExternalDisplayProfile(profile_))
            {
                reportEventSkip("onVolumeChanged", "Wrong device class (-50120) expected");
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.onVolumeChanged.unsubscribe" == method)
    {
        if (0 == onVolumeChangedSubId_)
        {
            if (onVolumeChangedRejected_)
            {
                std::cout << "  [OK] " << method << ": No subscription to remove after expected Wrong device class (-50120)"
                          << std::endl;
                reportStepCompletion();
                return;
            }
            std::cout << "  [WARN] No active Audio.onVolumeChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        auto r = IFireboltAccessor::Instance().AudioInterface().unsubscribe(onVolumeChangedSubId_);
        if (checkResult(r, method))
        {
            onVolumeChangedSubId_ = 0;
            reportStepCompletion();
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.onMuteChanged.subscribe" == method)
    {
        if (0 != onMuteChangedSubId_)
        {
            return;
        }

        onMuteChangedRejected_ = false;
        auto r = IFireboltAccessor::Instance()
                    .AudioInterface()
                    .subscribeOnMuteChanged([this](bool mute) {
                        std::cout << "  [EVENT] onMuteChanged: " << std::boolalpha << mute << std::endl;
                        auto r2 = IFireboltAccessor::Instance().AudioInterface().mute();
                        if (checkResult(r2, "Query Audio.mute"))
                        {
                            if (mute != *r2)
                            {
                                reportEventValidationFailure("onMuteChanged",
                                                             "Mismatch event payload != query response.");
                            }
                            else
                            {
                                reportEventValidationSuccess("onMuteChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationFailure("onMuteChanged", "Audio.mute query failed.");
                        }
                    });
        if (!r && isExternalDisplayProfile(profile_) && static_cast<int>(r.error()) == -50120)
        {
            onMuteChangedRejected_ = true;
            std::cout << "  [OK] " << method << ": Wrong device class (-50120), expected for profile "
                      << deviceProfileToString(profile_) << std::endl;
            reportEventSkip("onMuteChanged", "Subscription rejected with expected Wrong device class (-50120)");
            reportStepCompletion();
        }
        else if (checkResult(r, method))
        {
            onMuteChangedSubId_ = *r;
            std::cout << "  Subscribed. Subscription ID: " << onMuteChangedSubId_ << std::endl;
            if (isExternalDisplayProfile(profile_))
            {
                reportEventSkip("onMuteChanged", "Wrong device class (-50120) expected");
                reportStepCompletion(true);
            }
            else
            {
                reportStepCompletion();
            }
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.onMuteChanged.unsubscribe" == method)
    {
        if (0 == onMuteChangedSubId_)
        {
            if (onMuteChangedRejected_)
            {
                std::cout << "  [OK] " << method << ": No subscription to remove after expected Wrong device class (-50120)"
                          << std::endl;
                reportStepCompletion();
                return;
            }
            std::cout << "  [WARN] No active Audio.onMuteChanged subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        auto r = IFireboltAccessor::Instance().AudioInterface().unsubscribe(onMuteChangedSubId_);
        if (checkResult(r, method))
        {
            onMuteChangedSubId_ = 0;
            reportStepCompletion();
        }
        else
        {
            reportStepCompletion(true);
        }
    }
    else if ("Audio.unsubscribeAll" == method)
    {
        IFireboltAccessor::Instance().AudioInterface().unsubscribeAll();
        onVolumeChangedSubId_ = 0;
        onMuteChangedSubId_ = 0;
        std::cout << "  Unsubscribed from all Audio events." << std::endl;
        reportStepCompletion();
    }
    else
    {
        std::cout << "  [WARN] Unknown method: " << method << std::endl;
    }
}
