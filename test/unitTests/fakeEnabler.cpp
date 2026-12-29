//
// FILE            fakeEnabler.cpp
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <chrono>                                      // std::chrono::milliseconds
#include <cstring>                                     // strstr
#include <stdexcept>                                   // std::runtime_error
#include <string>                                      // std::string
#include <thread>                                      // std::this_thread

#include <ddspipe_core/types/topic/filter/WildcardDdsFilterTopic.hpp>  // WildcardDdsFilterTopic
#include <ddsenabler/dds_enabler_runner.hpp>           // create_dds_enabler
#include <ddsenabler/DDSEnabler.hpp>                   // DDSEnabler

#include "fakeEnabler.hpp"                             // Own interface

using eprosima::ddsenabler::CallbackSet;
using eprosima::ddsenabler::DDSEnabler;
using eprosima::ddsenabler::participants::UUID;
using eprosima::ddsenabler::yaml::EnablerConfiguration;
using eprosima::utils::ReturnCode;

CallbackSet            fakeCallbacks;
bool                   fakeCreateAnswer = true;
bool                   fakeAnswer       = true;
std::atomic<int>       fakeReloadAnswer{ReturnCode::RETCODE_OK};
std::atomic<const char*>  fakeReloadThrow{nullptr};
uint64_t               fakeRequestId    = 1;
UUID                   fakeUuid         = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0x00 };
std::function<void()>  fakeOnCreate;
std::function<void()>  fakeOnSend;
std::function<void()>  fakeOnClose;
std::atomic<bool>      fakeAlive{false};
std::recursive_mutex   fakeMutex;

static std::mutex      saidMutex;
static std::string     said;



// -----------------------------------------------------------------------------
//
// say - one call written down
//
static void say(const std::string& line)
{
    std::lock_guard<std::mutex> guard(saidMutex);
    said += line + "\n";
}



// -----------------------------------------------------------------------------
//
// fakeSaid / fakeForget / fakeAwait -
//
const char* fakeSaid()
{
    static std::string copy;

    std::lock_guard<std::mutex> guard(saidMutex);
    copy = said;
    return copy.c_str();
}

void fakeForget()
{
    std::lock_guard<std::mutex> guard(saidMutex);
    said.clear();
}

bool fakeAwait(const char* text, int timeoutMs)
{
    for (int ix = 0; ix <= timeoutMs; ix++)
    {
        if (strstr(fakeSaid(), text) != nullptr)
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false;
}



// -----------------------------------------------------------------------------
//
// sent - a call that sends: written down, under the Enabler's lock
//
static bool sent(const std::string& line)
{
    std::lock_guard<std::recursive_mutex> guard(fakeMutex);

    say(line);

    if (fakeOnSend)
        fakeOnSend();

    return fakeAnswer;
}



// -----------------------------------------------------------------------------
//
// uuidHex - a UUID's 32 digits
//
static std::string uuidHex(const UUID& uuid)
{
    std::string out;

    for (uint8_t byte : uuid)
    {
        out += "0123456789abcdef"[byte >> 4];
        out += "0123456789abcdef"[byte & 15];
    }

    return out;
}



// -----------------------------------------------------------------------------
//
// configurationText - the parts of the configuration that the tests look at
//
static std::string configurationText(const EnablerConfiguration& configuration)
{
    std::string out = "domain " + std::to_string(configuration.simple_configuration->domain.domain_id);

    for (const auto& address : configuration.simple_configuration->whitelist)
        out += " interface " + address;

    for (const auto& topic : configuration.ddspipe_configuration.allowlist)
        out += " allow " + dynamic_cast<const eprosima::ddspipe::core::types::WildcardDdsFilterTopic&>(topic.get_reference()).topic_name.get_value();

    if (configuration.ddspipe_configuration.log_configuration.stdout_enable == true)
        out += " stdout";

    return out;
}



namespace eprosima {
namespace ddsenabler {

DDSEnabler::DDSEnabler(const yaml::EnablerConfiguration& configuration, const CallbackSet&) : configuration_(configuration)
{
}

ReturnCode DDSEnabler::reload_configuration(yaml::EnablerConfiguration& configuration)
{
    say("reload " + configurationText(configuration));

    if (fakeReloadThrow.load() != nullptr)
        throw std::runtime_error(fakeReloadThrow.load());

    return ReturnCode(fakeReloadAnswer);
}

bool DDSEnabler::publish(const std::string& topic, const std::string& json)
{
    return sent("publish " + topic + " " + json);
}

bool DDSEnabler::announce_service(const std::string& service)
{
    return sent("announce " + service);
}

bool DDSEnabler::revoke_service(const std::string& service)
{
    return sent("revoke " + service);
}

bool DDSEnabler::send_service_request(const std::string& service, const std::string& json, uint64_t& requestId)
{
    requestId = fakeRequestId++;
    return sent("request " + std::to_string(requestId) + " " + service + " " + json);
}

bool DDSEnabler::send_service_reply(const std::string& service, const std::string& json, const uint64_t requestId)
{
    return sent("reply " + std::to_string(requestId) + " " + service + " " + json);
}

bool DDSEnabler::send_action_goal(const std::string& action, const std::string& json, participants::UUID& uuid)
{
    uuid = fakeUuid;
    ++fakeUuid[15];

    return sent("goal " + uuidHex(uuid) + " " + action + " " + json);
}

bool DDSEnabler::cancel_action_goal(const std::string& action, const participants::UUID& uuid, const int64_t)
{
    return sent("cancel " + uuidHex(uuid) + " " + action);
}

bool create_dds_enabler(yaml::EnablerConfiguration configuration, const CallbackSet& callbacks, std::shared_ptr<DDSEnabler>& enabler)
{
    fakeCallbacks = callbacks;
    say("create " + configurationText(configuration));

    if (fakeOnCreate)
        fakeOnCreate();

    if (fakeCreateAnswer == false)
        return false;

    fakeAlive = true;
    enabler   = std::shared_ptr<DDSEnabler>(new DDSEnabler(configuration, callbacks), [](DDSEnabler* enablerP)
    {
        if (fakeOnClose)
            fakeOnClose();

        fakeAlive = false;
        delete enablerP;
    });

    return true;
}

}  // namespace ddsenabler
}  // namespace eprosima
