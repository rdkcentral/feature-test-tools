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

#include "presentationTest.h"

#include <firebolt/firebolt.h>
#include <iostream>

using namespace Firebolt;

PresentationTest::PresentationTest()
    : TestModuleBase("Presentation")
{
    // Keep the event subscriptions at the top of the list so that they are run first in auto mode.
    // Auto mode will only execute the unsubscribe when teardown is triggered.
    methods_.push_back("Presentation.onFocusedChanged.subscribe");
    methods_.push_back("Presentation.onFocusedChanged.unsubscribe");
    methods_.push_back("Presentation.unsubscribeAll");
    methods_.push_back("Presentation.focused");
}

void PresentationTest::runMethod(const std::string& method)
{
    std::cout << "[Presentation] Running: " << method << std::endl;

    if (method == "Presentation.focused")
    {
        auto r = IFireboltAccessor::Instance()
                     .PresentationInterface()
                     .focused();
        if (checkResult(r, method))
        {
            std::cout << "  focused: " << std::boolalpha << *r << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Presentation.onFocusedChanged.subscribe")
    {
        if (lastSubId_ != 0)
        {
            // Already subscribed, drop to avoid multiple subscriptions.
            return;
        }

        auto r = IFireboltAccessor::Instance()
                    .PresentationInterface()
                    .subscribeOnFocusedChanged([this](bool focused) {
                        std::cout << "  [EVENT] onFocusedChanged: focused="
                                  << std::boolalpha << focused << std::endl;
                        // Invoke related method to confirm what is the current state of focused.
                        auto r2 = IFireboltAccessor::Instance()
                                     .PresentationInterface()
                                     .focused();
                        if (checkResult(r2, "Query Presentation.focused"))
                        {
                            std::cout << "  Query Response focused: " << std::boolalpha << *r2 << std::endl;
                            if (focused != *r2)
                            {
                                std::cout << "  [ERROR] onFocusedChanged event value does not match query response." << std::endl;
                                reportEventValidationFailure("onFocusedChanged", "Mismatch event payload != query response.");
                            } else {
                                reportEventValidationSuccess("onFocusedChanged");
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationQueryFailure("onFocusedChanged",
                                                              "Presentation.focused query failed.");
                        }
                    });
        if (checkResult(r, method))
        {
            lastSubId_ = *r;
            std::cout << "  Subscribed onFocusedChanged, sub ID: " << lastSubId_ << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Presentation.onFocusedChanged.unsubscribe")
    {
        if (lastSubId_ == 0)
        {
            std::cout << "  [WARN] No active Presentation subscription. Subscribe first." << std::endl;
            reportStepCompletion(true);
            return;
        }
        std::cout << "  Unsubscribing ID: " << lastSubId_ << std::endl;
        auto r = IFireboltAccessor::Instance()
                     .PresentationInterface()
                     .unsubscribe(lastSubId_);
        if (checkResult(r, method))
        {
            lastSubId_ = 0;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Presentation.unsubscribeAll")
    {
        IFireboltAccessor::Instance().PresentationInterface().unsubscribeAll();
        lastSubId_ = 0;
        std::cout << "  Unsubscribed from all Presentation events." << std::endl;
        reportStepCompletion();
    }
    else
    {
        std::cout << "  [WARN] Unknown method: " << method << std::endl;
    }
}
