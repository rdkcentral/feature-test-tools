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
 *
 * NOTE: Actions/Intents availability depends on build/runtime configuration.
 *       This module is excluded when the application is started with --firebolt8.
 */

#include "actionsTest.h"

#include <firebolt/firebolt.h>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

using namespace Firebolt;
using namespace Firebolt::Actions;
using Json = nlohmann::json;

namespace
{
bool validateIntentResponseSchema(const Json& response, std::string& error)
{
    if (!response.is_object())
    {
        error = "Response is not a JSON object.";
        return false;
    }

    if (!response.contains("intent") || !response["intent"].is_object())
    {
        error = "Missing or invalid 'intent' object.";
        return false;
    }

    const Json& intent = response["intent"];
    if (!intent.empty() &&
        (!intent.contains("action") || !intent["action"].is_string() || intent["action"].get<std::string>().empty()))
    {
        error = "Missing or invalid 'intent.action' string.";
        return false;
    }

    if (intent.contains("context"))
    {
        if (!intent["context"].is_object())
        {
            error = "'intent.context' must be an object when provided.";
            return false;
        }
        if (intent["context"].contains("source") && !intent["context"]["source"].is_string())
        {
            error = "'intent.context.source' must be a string when provided.";
            return false;
        }
    }

    if (!response.contains("intentId") || !response["intentId"].is_number_unsigned())
    {
        error = "Missing or invalid 'intentId' unsigned number.";
        return false;
    }

    return true;
}

bool toIntentResponseJson(const Intent& intent, Json& response, std::string& error)
{
    error.clear();
    try
    {
        response = {
            { "intent", Json::parse(intent.intent) },
            { "intentId", intent.intentId }
        };
    }
    catch (const Json::parse_error& exception)
    {
        error = std::string("Intent payload is not valid JSON: ") + exception.what();
        return false;
    }

    return validateIntentResponseSchema(response, error);
}

void printIntentSummary(const Json& response, const std::string& prefix)
{
    const Json& intent = response["intent"];
    std::cout << prefix << " validated response JSON: " << response.dump() << std::endl;
    if (intent.empty())
    {
        std::cout << prefix << " empty intent, intentId=" << response["intentId"].get<uint32_t>() << std::endl;
        return;
    }
    std::cout << prefix << " action=" << intent["action"].get<std::string>()
              << ", source=";
    if (intent.contains("context") && intent["context"].contains("source"))
    {
        std::cout << intent["context"]["source"].get<std::string>();
    }
    else
    {
        std::cout << "(none)";
    }
    std::cout << ", intentId=" << response["intentId"].get<uint32_t>() << std::endl;
}
} // namespace

ActionsTest::ActionsTest()
    : TestModuleBase("Actions")
{
    // Keep the event subscriptions at the top of the list so that they are run first in auto mode.
    // Auto mode will only execute the unsubscribe when teardown is triggered.
    methods_.push_back("Actions.onIntent.subscribe");
    methods_.push_back("Actions.onIntent.unsubscribe");
    methods_.push_back("Actions.onIntentChanged.subscribe");
    methods_.push_back("Actions.onIntentChanged.unsubscribe");
    methods_.push_back("Actions.unsubscribeAll");
    methods_.push_back("Actions.intent");
    methods_.push_back("Actions.start");
}

void ActionsTest::runMethod(const std::string& method)
{
    std::cout << "[Actions] Running: " << method << std::endl;

    if (method == "Actions.intent")
    {
        auto r = IFireboltAccessor::Instance()
                     .ActionsInterface()
                     .intent();
        if (checkResult(r, method))
        {
            Json response;
            std::string schemaError;
            if (toIntentResponseJson(*r, response, schemaError))
            {
                printIntentSummary(response, "  intent");
                reportStepCompletion();
            }
            else
            {
                std::cout << "  [ERROR] Invalid intent response: " << schemaError << std::endl;
                reportStepCompletion(true);
            }
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Actions.start")
    {
        const std::string action         = paramFromConsole("intent.action", "home");
        const std::string contextSrc     = paramFromConsole("intent.context.source (leave empty to omit)", "send-intent");
        const std::string handlerAppIdIn = paramFromConsole("handlerAppId (leave empty to use default)", "com.rdkcentral.refui");

        Json intentData = { { "action", action } };
        if (!contextSrc.empty())
        {
            intentData["context"] = { { "source", contextSrc } };
        }

        std::optional<std::string> handlerAppId;
        if (!handlerAppIdIn.empty())
        {
            handlerAppId = handlerAppIdIn;
        }

        auto r = IFireboltAccessor::Instance()
                     .ActionsInterface()
                     .start(intentData.dump(), handlerAppId);
        if (checkResult(r, method))
        {
            std::cout << "  Actions.start completed." << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Actions.onIntent.subscribe" || method == "Actions.onIntentChanged.subscribe")
    {
        const bool useChangedAlias = method == "Actions.onIntentChanged.subscribe";
        auto& subscriptionId = useChangedAlias ? onIntentChangedSubId_ : onIntentSubId_;
        if (subscriptionId != 0)
        {
            // Already subscribed, drop to avoid duplicate subscriptions.
            return;
        }

        const std::string eventName = useChangedAlias ? "onIntentChanged" : "onIntent";
        auto makeCallback = [this, eventName]() {
            return [this, eventName](const Intent& intent) {
                        Json eventResponse;
                        std::string schemaError;
                        if (!toIntentResponseJson(intent, eventResponse, schemaError))
                        {
                            std::cout << "  [ERROR] Invalid " << eventName << " event: "
                                      << schemaError << std::endl;
                            reportEventValidationFailure(eventName, schemaError);
                            return;
                        }
                        printIntentSummary(eventResponse, "  [EVENT] " + eventName);
                        // Invoke related method to confirm what is the current state of the intent.
                        auto r2 = IFireboltAccessor::Instance()
                                        .ActionsInterface()
                                        .intent();
                        if (checkResult(r2, "Actions.intent"))
                        {
                            Json queryResponse;
                            if (!toIntentResponseJson(*r2, queryResponse, schemaError))
                            {
                                std::cout << "  [ERROR] Invalid Actions.intent response: " << schemaError << std::endl;
                                reportEventValidationFailure(eventName, schemaError);
                                return;
                            }
                            printIntentSummary(queryResponse, "  Querying Actions.intent");
                            if (eventResponse["intentId"] != queryResponse["intentId"] ||
                                eventResponse["intent"] != queryResponse["intent"])
                            {
                                std::cout << "  [ERROR] " << eventName
                                          << " event payload does not match Actions.intent query response."
                                          << std::endl;
                                reportEventValidationFailure(eventName,
                                                             "Mismatch event payload != query response.");
                            } else {
                                reportEventValidationSuccess(eventName);
                                reportStepCompletion();
                            }
                        }
                        else
                        {
                            reportEventValidationQueryFailure(eventName, "Actions.intent query failed.");
                        }
                    };
        };

        auto& actions = IFireboltAccessor::Instance().ActionsInterface();
        auto r = useChangedAlias ? actions.subscribeOnIntentChanged(makeCallback())
                                 : actions.subscribeOnIntent(makeCallback());
        if (checkResult(r, method))
        {
            subscriptionId = *r;
            std::cout << "  Subscribed. Subscription ID: " << subscriptionId << std::endl;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Actions.onIntent.unsubscribe" || method == "Actions.onIntentChanged.unsubscribe")
    {
        const bool useChangedAlias = method == "Actions.onIntentChanged.unsubscribe";
        auto& subscriptionId = useChangedAlias ? onIntentChangedSubId_ : onIntentSubId_;
        if (subscriptionId == 0)
        {
            std::cout << "  [WARN] No active " << method << " subscription. Subscribe first."
                      << std::endl;
            reportStepCompletion(true);
            return;
        }

        std::cout << "  Unsubscribing ID: " << subscriptionId << std::endl;
        auto r = IFireboltAccessor::Instance()
                     .ActionsInterface()
                     .unsubscribe(subscriptionId);
        if (checkResult(r, method))
        {
            subscriptionId = 0;
            reportStepCompletion();
        } else {
            // Report step completion with failure if the call failed.
            reportStepCompletion(true);
        }
    }
    else if (method == "Actions.unsubscribeAll")
    {
        IFireboltAccessor::Instance().ActionsInterface().unsubscribeAll();
        onIntentSubId_ = 0;
        onIntentChangedSubId_ = 0;
        std::cout << "  Unsubscribed from all Actions events." << std::endl;
        reportStepCompletion();
    }
    else
    {
        std::cout << "  [WARN] Unknown method: " << method << std::endl;
    }
}
