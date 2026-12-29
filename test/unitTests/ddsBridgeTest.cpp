//
// FILE            ddsBridgeTest.cpp
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The plugin between two that are played: the broker (corBridge's bridgeTestBroker) and the DDS Enabler (fakeEnabler).
// The tests use the plugin as those two do - through the BridgeDriver, and through the callbacks it gives the Enabler.
//
#include <atomic>                                      // std::atomic
#include <chrono>                                      // std::chrono
#include <condition_variable>                          // std::condition_variable
#include <cstdio>                                      // fopen, fwrite, fclose, rename
#include <cstdlib>                                     // mkdtemp, free
#include <cstring>                                     // strstr, strlen
#include <filesystem>                                  // std::filesystem
#include <fstream>                                     // std::ifstream
#include <functional>                                  // std::function
#include <mutex>                                       // std::mutex
#include <sstream>                                     // std::stringstream
#include <string>                                      // std::string
#include <thread>                                      // std::thread

#include <dlfcn.h>                                     // dlopen
#include <fastcdr/config.h>                            // FASTCDR_VERSION_STR
#include <fastdds/config.hpp>                          // FASTDDS_VERSION_STR
#include <ddsenabler/library/config.h>                 // DDSENABLER_VERSION_MAJOR, DDSENABLER_VERSION_MINOR

#include "ddsBridge.hpp"                               // BridgeDriver, BridgeServer
#include "fakeEnabler.hpp"                             // fakeCallbacks, fakeSaid, ...
#include "version.h"                                   // CORDDSBRIDGE_VERSION

extern "C"
{
#include "corAlloc/CorAlloc.h"                         // CorAlloc
#include "corAlloc/corAllocBufferInit.h"               // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"              // corAllocBufferReset
#include "corJson/CorJson.h"                           // CorJson
#include "corJson/corJsonCreate.h"                     // corJsonCreate
#include "corJson/corJsonParse.h"                      // corJsonParse
#include "corTree/corTreeLookup.h"                     // corTreeLookup
#include "corBridge/bridgeTestBroker.h"                // testBroker, testBrokerSaid, ...
#include "mocks.h"                                     // COR_TEST, COR_CHECK, *Mock

void bridgeRegister(BridgeDriver* driverP);
}

using eprosima::ddsenabler::participants::ActionInfo;
using eprosima::ddsenabler::participants::ServiceInfo;
using eprosima::ddsenabler::participants::StatusCode;
using eprosima::ddsenabler::participants::TopicInfo;
using eprosima::ddsenabler::participants::UUID;

static BridgeDriver  driver;
static std::string   dir;                              // a directory of the test's own
static std::string   configPath;                       // the --bridgeConfig file, in it

static const char*   MODULE = "\"ddsmodule\": { \"dds\": { \"domain\": 7 } }";



// -----------------------------------------------------------------------------
//
// Files
//
static std::string dirMake()
{
    const char* tmp    = getenv("TMPDIR");
    std::string path   = std::string((tmp != nullptr) ? tmp : "/tmp") + "/ddsBridgeTest.XXXXXX";

    COR_CHECK(mkdtemp((char*) path.data()) != nullptr);
    return path;
}

static void fileWrite(const std::string& path, const std::string& text)
{
    FILE* fP = fopen(path.c_str(), "wb");

    __real_fwrite(text.data(), 1, text.size(), fP);
    __real_fclose(fP);
}

static std::string fileRead(const std::string& path)
{
    std::ifstream     file(path, std::ios::binary);
    std::stringstream text;

    text << file.rdbuf();
    return text.str();
}



// -----------------------------------------------------------------------------
//
// The clock - clockAhead: how many nanoseconds the plugin's clock is ahead of the system's
//
static std::atomic<long> ahead{0};

static long nowMock()
{
    return __real__ZNSt6chrono3_V212steady_clock3nowEv() + ahead;
}

static int waitMock(pthread_cond_t* condP, pthread_mutex_t* mutexP, clockid_t clock, const struct timespec* untilP)
{
    long            until = untilP->tv_sec * 1000000000L + untilP->tv_nsec - ahead;
    struct timespec ts    = { until / 1000000000L, until % 1000000000L };

    return __real_pthread_cond_clockwait(condP, mutexP, clock, &ts);
}

static void clockAhead(std::chrono::milliseconds ms)
{
    ahead = ahead + ms.count() * 1000000L;
}



// -----------------------------------------------------------------------------
//
// bridgeUp / bridgeDown - the plugin registered and started with this configuration file; closed, its directory removed
//
static int bridgeUp(const std::string& config)
{
    if (dir.empty() == true)
        dir = dirMake();

    configPath = dir + "/bridges.json";
    fileWrite(configPath, config);

    _ZNSt6chrono3_V212steady_clock3nowEvMock = nowMock;
    pthread_cond_clockwaitMock               = waitMock;

    driver            = {};
    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    return driver.init(configPath.c_str(), &testBroker);
}

static void bridgeDown()
{
    driver.close();
    if (dir.empty() == false)
        std::filesystem::remove_all(dir);
}

static std::string config(const std::string& ngsild)
{
    return std::string("{ \"dds\": { ") + MODULE + ", \"ngsild\": " + ngsild + " } }";
}

static void up()
{
    COR_CHECK_INT(bridgeUp(config("{}")), BRIDGE_OK);
}



// -----------------------------------------------------------------------------
//
// Gate - a thread waits at it until the test opens it
//
class Gate
{
public:
    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++waiting;
        changed.notify_all();
        changed.wait(lock, [this] { return open; });
    }

    bool someoneWaits()
    {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(10), [this] { return waiting > 0; });
    }

    void release()
    {
        std::unique_lock<std::mutex> lock(mutex);
        open = true;
        changed.notify_all();
    }

private:
    std::mutex               mutex;
    std::condition_variable  changed;
    int                      waiting = 0;
    bool                     open    = false;
};

static Gate gate;



// -----------------------------------------------------------------------------
//
// await - until the condition is true; false: not within the time
//
static bool await(std::function<bool()> condition, int timeoutMs = 5000)
{
    for (int ix = 0; ix < timeoutMs; ix++)
    {
        if (condition() == true)
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return condition();
}



// -----------------------------------------------------------------------------
//
// envelope - a sample as the Enabler hands it over (README of the Enabler: "id", the topic with "type" and "data", "type")
//
static std::string envelope(const std::string& topic, const std::string& type, const std::string& sample)
{
    return "{\"id\":\"01.0f.70|0.0.12.3\",\"" + topic + "\":{\"type\":\"" + type + "\",\"data\":{\"0.0.7\":" + sample + "}},\"type\":\"fastdds\"}";
}

#define SAMPLE_META(time)  "{\"instanceHandleId\":\"0.0.7\",\"participantId\":\"01.0f.70\",\"ddsDataType\":\"T_\",\"publishedAt\":" #time "}"
#define REPLY_META(id)     "{\"requestId\":" #id ",\"instanceHandleId\":\"0.0.7\",\"participantId\":\"01.0f.70|0.0.12.3\",\"ddsDataType\":\"T_\"}"

static void sample(const char* topic, const char* json, int64_t time)
{
    fakeCallbacks.dds.data_notification(topic, envelope(topic, "T_", json).c_str(), time);
}



//
// ------------------------------- start and stop
//

COR_TEST(theModuleSectionGoesToTheEnabler)
{
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 42, \"transport\": \"udp\", \"whitelist-interfaces\": [ \"127.0.0.1\" ],"
                           " \"allowlist\": [ { \"name\": \"rt/*\" } ], \"blocklist\": null }, \"specs\": { \"threads\": 3 } } } }"), BRIDGE_OK);

    COR_CHECK_STR(fakeSaid(), "create domain 42 interface 127.0.0.1 allow rt/*\n");
    COR_CHECK(fakeAlive);
    bridgeDown();
    COR_CHECK(fakeAlive == false);
}

COR_TEST(everyKindOfJsonValueReachesTheReader)
{
    // max-tx-rate is a float, keyed a boolean; the reader refuses a value it cannot read as its type
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 1, \"topics\": [ { \"name\": \"rt/a\","
                           " \"qos\": { \"max-tx-rate\": 2.5, \"keyed\": true } } ] } } } }"), BRIDGE_OK);
    COR_CHECK_STR(fakeSaid(), "create domain 1\n");
    bridgeDown();

    // A null in a list stays one, which is no address
    dir = "";
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ddsmodule\": { \"dds\": { \"whitelist-interfaces\": [ null ] } } } }"), BRIDGE_ERR);
    bridgeDown();
}

COR_TEST(noStartWithoutABrokerOrAFile)
{
    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    COR_CHECK_INT(driver.init("/nowhere", nullptr), BRIDGE_ERR);
    COR_CHECK_INT(driver.init(nullptr, &testBroker), BRIDGE_ERR);
    COR_CHECK_INT(driver.init("/nowhere/bridges.json", &testBroker), BRIDGE_ERR);
    COR_CHECK_STR(fakeSaid(), "");
    driver.close();
}

COR_TEST(noStartWithoutAModuleSection)
{
    COR_CHECK_INT(bridgeUp(""), BRIDGE_ERR);
    COR_CHECK_INT(bridgeUp("{ not JSON"), BRIDGE_ERR);
    COR_CHECK_INT(bridgeUp("[ 1 ]"), BRIDGE_ERR);
    COR_CHECK_INT(bridgeUp("{ \"dds\": 1 }"), BRIDGE_ERR);
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ngsild\": {} } }"), BRIDGE_ERR);
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ddsmodule\": \"x\" } }"), BRIDGE_ERR);
    COR_CHECK_STR(fakeSaid(), "");
    bridgeDown();
}

COR_TEST(aDirectoryIsNoConfigurationFile)
{
    dir = dirMake();
    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    COR_CHECK_INT(driver.init(dir.c_str(), &testBroker), BRIDGE_ERR);
    COR_CHECK_STR(fakeSaid(), "");
    bridgeDown();
}

static size_t freadHalf(void* buf, size_t size, size_t n, FILE* fP)
{
    return __real_fread(buf, size, n / 2, fP);
}

COR_TEST(noStartWithAFileReadInPart)
{
    freadMock = freadHalf;
    COR_CHECK_INT(bridgeUp(config("{}")), BRIDGE_ERR);
    COR_CHECK_STR(fakeSaid(), "");
    bridgeDown();
}

COR_TEST(theEnablerRefusesToStart)
{
    fakeCreateAnswer = false;
    COR_CHECK_INT(bridgeUp(config("{}")), BRIDGE_ERR);

    // Nothing is carried anywhere from here on
    COR_CHECK_INT(driver.publish("rt/a", "{}"), BRIDGE_ERR);
    sample("rt/a", "1", 1);
    COR_CHECK_STR(testBrokerSaid(), "");
    bridgeDown();
}

COR_TEST(aConfigurationTheReaderRefuses)
{
    COR_CHECK_INT(bridgeUp("{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": \"seven\" } } } }"), BRIDGE_ERR);
    COR_CHECK_STR(fakeSaid(), "");
    bridgeDown();
}

COR_TEST(servicesAndActionsThatAreNoObjects)
{
    COR_CHECK_INT(bridgeUp(config("{ \"services\": \"add\", \"actions\": 17 }")), BRIDGE_OK);
    COR_CHECK_INT(driver.channelAdd("add", BridgeChannelService, BridgeDirectionOut), BRIDGE_OK);
    bridgeDown();

    dir = "";
    COR_CHECK_INT(bridgeUp(config("{ \"services\": [ { \"requestType\": \"x\" } ], \"actions\": [ \"a\" ] }")), BRIDGE_OK);
    bridgeDown();
}

COR_TEST(theDriverWithNothingStarted)
{
    char  err[64];
    char* json = nullptr;

    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    COR_CHECK_INT(driver.publish("rt/a", "1"), BRIDGE_ERR);
    COR_CHECK_INT(driver.serviceInvoke("add", "1"), BRIDGE_ERR);
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "1", 5), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalSend("fib", "1", 5), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalCancel("fib", 5), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.inventory(nullptr, 0, 0, &json, err, sizeof(err)), BRIDGE_ERR);
    COR_CHECK_STR(err, "the DDS Enabler is not running");
    COR_CHECK(json == nullptr);

    const BridgeServer* serverP = driver.serverIface();
    COR_CHECK_INT(serverP->abiVersion, BRIDGE_ABI_VERSION);
    COR_CHECK_INT(serverP->serviceServe("add", [](const char*, const char*, const char*, uint64_t, int64_t) { return 0; }), BRIDGE_ERR);
    COR_CHECK_INT(serverP->serviceReply("add", 1, "{}"), BRIDGE_ERR);
}

COR_TEST(argumentsThatAreMissing)
{
    up();
    COR_CHECK_INT(driver.channelAdd(nullptr, BridgeChannelTopic, BridgeDirectionIn), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.channelAdd("", BridgeChannelTopic, BridgeDirectionIn), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.channelDel(nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.publish(nullptr, "1"), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.publish("rt/a", nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.serviceInvoke(nullptr, "1"), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.serviceInvoke("add", nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.serviceInvokeTracked(nullptr, "1", 5), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "1", 0), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.actionGoalSend("fib", nullptr, 5), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.actionGoalSend("fib", "1", 0), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(driver.actionGoalCancel(nullptr, 5), BRIDGE_BAD_INPUT);

    const BridgeServer* serverP = driver.serverIface();
    COR_CHECK_INT(serverP->serviceServe(nullptr, nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(serverP->serviceServe("add", nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(serverP->serviceUnserve(nullptr), BRIDGE_BAD_INPUT);
    COR_CHECK_INT(serverP->serviceReply("add", 1, nullptr), BRIDGE_BAD_INPUT);

    TopicInfo                                 topic;
    ServiceInfo                               service;
    ActionInfo                                action;
    UUID                                      uuid = {};
    std::unique_ptr<const unsigned char[]>    bytes;
    uint32_t                                  size;

    fakeCallbacks.dds.data_notification(nullptr, "{}", 1);
    fakeCallbacks.dds.data_notification("rt/a", nullptr, 1);
    fakeCallbacks.dds.type_notification(nullptr, "", (const unsigned char*) "x", 1, "");
    fakeCallbacks.dds.type_notification("T_", "", nullptr, 1, "");
    fakeCallbacks.dds.type_notification("T_", "", (const unsigned char*) "x", 0, "");
    fakeCallbacks.dds.topic_notification(nullptr, topic);
    COR_CHECK(fakeCallbacks.dds.type_query(nullptr, bytes, size) == false);
    COR_CHECK(fakeCallbacks.dds.type_query("T_", bytes, size) == false);
    COR_CHECK(fakeCallbacks.dds.topic_query(nullptr, topic) == false);
    fakeCallbacks.service.service_notification(nullptr, service);
    fakeCallbacks.service.service_reply_notification(nullptr, "{}", 1, 1);
    fakeCallbacks.service.service_reply_notification("add", nullptr, 1, 1);
    fakeCallbacks.service.service_request_notification(nullptr, "{}", 1, 1);
    COR_CHECK(fakeCallbacks.service.service_query(nullptr, service) == false);
    fakeCallbacks.action.action_notification(nullptr, action);
    fakeCallbacks.action.action_feedback_notification(nullptr, "{}", uuid, 1);
    fakeCallbacks.action.action_result_notification("fib", nullptr, uuid, 1);
    fakeCallbacks.action.action_status_notification(nullptr, uuid, StatusCode::ACCEPTED, "", 1);
    COR_CHECK(fakeCallbacks.action.action_query(nullptr, action) == false);

    // One that is complete, behind them all: none of them reached the broker
    sample("rt/last", "1", 9);
    COR_CHECK(testBrokerAwait("rt/last", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/last 1 " SAMPLE_META(9) " 9\n");
    COR_CHECK_STR(fakeSaid(), "create domain 7\n");
    bridgeDown();
}

COR_TEST(nothingReachesTheBrokerAfterClose)
{
    UUID        uuid = {};
    ServiceInfo service;

    up();
    bridgeDown();

    sample("rt/a", "1", 1);
    fakeCallbacks.action.action_feedback_notification("fib", "{}", uuid, 1);
    fakeCallbacks.service.service_notification("add", service);
    fakeCallbacks.log("f.cpp", 1, "f", 1, "text");
    COR_CHECK_STR(testBrokerSaid(), "");
    driver.close();                                    // a second close is harmless
}

//
// The Enabler goes on delivering until it is gone. What comes meanwhile is still judged by the Channels
//
COR_TEST(aChannelIsWhatItIsUntilTheEnablerIsGone)
{
    up();
    driver.channelAdd("rt/out", BridgeChannelTopic, BridgeDirectionOut);
    driver.channelAdd("rt/in",  BridgeChannelTopic, BridgeDirectionIn);

    fakeOnClose = []
    {
        sample("rt/out", "1", 1);
        sample("rt/in",  "2", 2);
        COR_CHECK(testBrokerAwait("rt/in", 5000));
    };

    bridgeDown();
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/in 2 " SAMPLE_META(2) " 2\n");
}

COR_TEST(aPublishThatIsUnderWayAtClose)
{
    std::atomic<bool> aliveAtTheEnd{false};

    up();
    fakeOnSend = [&] { gate.wait(); aliveAtTheEnd = fakeAlive.load(); };

    std::thread publisher([] { COR_CHECK_INT(driver.publish("rt/a", "1"), BRIDGE_OK); });
    COR_CHECK(gate.someoneWaits());

    driver.close();
    gate.release();
    publisher.join();
    COR_CHECK(aliveAtTheEnd);
    COR_CHECK(await([] { return fakeAlive == false; }));
    COR_CHECK_INT(driver.publish("rt/a", "1"), BRIDGE_ERR);
    bridgeDown();
}

COR_TEST(closeWaitsForTheDelivery)
{
    static std::atomic<int> delivered{0};

    testBroker.sampleMetaIn = [](const char*, const char*, const char*, const char*, int64_t) { gate.wait(); ++delivered; return BRIDGE_OK; };
    up();

    sample("rt/a", "1", 1);
    COR_CHECK(gate.someoneWaits());
    sample("rt/a", "2", 2);                            // still queued at close: discarded

    std::thread closer([] { driver.close(); });
    COR_CHECK(await([] { return fakeAlive == false; }));
    COR_CHECK_INT(delivered, 0);
    gate.release();
    closer.join();
    COR_CHECK_INT(delivered, 1);
    bridgeDown();
}

COR_TEST(closeWaitsForALogMessage)
{
    static std::atomic<bool> closed{false};

    testBroker.logFunction = [](int, const char*, int, const char*, const char*) { gate.wait(); };
    up();

    std::thread logger([] { fakeCallbacks.log("f.cpp", 1, "f", 1, "text"); });
    COR_CHECK(gate.someoneWaits());

    std::thread closer([] { driver.close(); closed = true; });
    COR_CHECK(await([] { return closed.load(); }, 200) == false);
    gate.release();
    logger.join();
    closer.join();
    bridgeDown();
}

COR_TEST(theVersionsAskedForByTwoAtOnce)
{
    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    std::string other;
    std::thread thread([&] { other = driver.versionInfo(); });
    std::string mine = driver.versionInfo();

    thread.join();
    COR_CHECK_STR(mine.c_str(), other.c_str());
}

static bool ends(const std::string& s, const std::string& end)
{
    return (s.size() >= end.size()) && (s.compare(s.size() - end.size(), end.size(), end) == 0);
}

//
// What the loader opened: libfastdds.so.3.6.2.0 says more than the header's 3.6.2. The test program does not load
// libddsenabler: its version is then the one compiled against, major and minor
//
COR_TEST(theVersionsOfTheLibraries)
{
    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    std::string version = driver.versionInfo();
    std::string enabler = std::to_string(DDSENABLER_VERSION_MAJOR) + "." + std::to_string(DDSENABLER_VERSION_MINOR);

    COR_CHECK_STR(version.substr(0, version.find("3.")).c_str(), "dds " CORDDSBRIDGE_VERSION " (Fast DDS ");
    COR_CHECK(version.find("Fast DDS " FASTDDS_VERSION_STR) != std::string::npos);
    COR_CHECK(version.find(", Fast CDR " FASTCDR_VERSION_STR) != std::string::npos);
    COR_CHECK(ends(version, ", DDS Enabler " + enabler + ")"));
}

COR_TEST(theVersionOfTheEnablerThatIsLoaded)
{
    std::string enabler = std::to_string(DDSENABLER_VERSION_MAJOR) + "." + std::to_string(DDSENABLER_VERSION_MINOR);

    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);
    COR_CHECK(dlopen("libddsenabler.so.1", RTLD_LAZY | RTLD_LOCAL) != nullptr);

    std::string version = driver.versionInfo();
    COR_CHECK(version.find(", DDS Enabler " + enabler + ".") != std::string::npos);
}



//
// ------------------------------- the configuration file, changed while the bridge runs
//

COR_TEST(aChangeOfTheFileIsReloaded)
{
    up();
    fileWrite(configPath, "{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 7, \"allowlist\": [ { \"name\": \"rt/new\" } ] } } } }");
    COR_CHECK(fakeAwait("reload domain 7 allow rt/new\n", 10000));
    COR_CHECK(strstr(fakeSaid(), "stdout") == nullptr);
    bridgeDown();
}

COR_TEST(aChangeTheEnablerDoesNotTake)
{
    fakeReloadAnswer = eprosima::utils::ReturnCode::RETCODE_NO_DATA;
    up();

    fileWrite(configPath, "{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 8 } } } }");
    COR_CHECK(fakeAwait("reload domain 8\n", 10000));

    fakeReloadAnswer = eprosima::utils::ReturnCode::RETCODE_ERROR;
    fileWrite(configPath, "{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 9 } } } }");
    COR_CHECK(fakeAwait("reload domain 9\n", 10000));

    fakeReloadThrow = "no";
    fileWrite(configPath, "{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 10 } } } }");
    COR_CHECK(fakeAwait("reload domain 10\n", 10000));

    // Not JSON: not given to the Enabler - and what comes after it is
    fakeReloadThrow = nullptr;
    fakeForget();
    fileWrite(configPath, "{ \"dds\": ");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    COR_CHECK_STR(fakeSaid(), "");
    fileWrite(configPath, "{ \"dds\": { \"ddsmodule\": { \"dds\": { \"domain\": 11 } } } }");
    COR_CHECK(fakeAwait("reload domain 11\n", 10000));
    bridgeDown();
}



//
// ------------------------------- samples
//

COR_TEST(onlyTheMessageCrossesTheSeam)
{
    up();
    driver.channelAdd("rt/pose", BridgeChannelTopic, BridgeDirectionIn);
    sample("rt/pose", "{\"x\":1.5,\"s\":\"a \\\"b\\\" \\n\",\"v\":[1,true,null]}", 1700000000000000000);
    COR_CHECK(testBrokerAwait("rt/pose", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/pose {\"x\":1.5,\"s\":\"a \\\"b\\\" \\n\",\"v\":[1,true,null]} "
                                    SAMPLE_META(1700000000000000000) " 1700000000000000000\n");
    bridgeDown();
}

COR_TEST(anEnvelopeKeyedByAnotherName)
{
    up();
    fakeCallbacks.dds.data_notification("rt/pose", envelope("pose", "T_", "{\"x\":1}").c_str(), 5);
    COR_CHECK(testBrokerAwait("rt/pose", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/pose {\"x\":1} " SAMPLE_META(5) " 5\n");
    bridgeDown();
}

COR_TEST(whatIsNoEnvelopeIsPassedOnAsItIs)
{
    const char* jsons[] = { "17", "not JSON", "[1,2]", "{\"a\":1}", "{\"rt/a\":5}", "{\"rt/a\":{\"data\":5}}", "{\"rt/a\":{\"data\":{}}}", "{\"rt/a\":{\"x\":{}}}" };

    up();
    for (const char* json : jsons)
    {
        std::string line = std::string("sampleIn dds rt/a ") + json + " 3\n";

        testBrokerForget();
        fakeCallbacks.dds.data_notification("rt/a", json, 3);
        COR_CHECK(testBrokerAwait("\n", 5000));
        COR_CHECK_STR(testBrokerSaid(), line.c_str());
    }
    bridgeDown();
}

COR_TEST(theMetaHoldsWhatTheEnvelopeSaid)
{
    up();

    // No id, no type, no time: none of them in the meta. A quote and a backslash are escaped, a control character is not there
    fakeCallbacks.dds.data_notification("rt/a", "{\"rt/a\":{\"data\":{\"\":1}}}", 0);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/a 1 {} 0\n");

    testBrokerForget();
    fakeCallbacks.dds.data_notification("rt/a", "{\"id\":7,\"rt/a\":{\"type\":\"q\\\"b\\\\c\\n\",\"data\":{\"\":1}}}", 0);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/a 1 {\"ddsDataType\":\"q\\\"b\\\\c\"} 0\n");

    testBrokerForget();
    fakeCallbacks.dds.data_notification("rt/a", "{\"rt/a\":{\"data\":{\"\":1}}}", 4);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/a 1 {\"publishedAt\":4} 4\n");
    bridgeDown();
}

COR_TEST(aSampleBiggerThanEveryBuffer)
{
    std::string big = "{\"data\":\"" + std::string(300000, 'x') + "\"}";
    static std::string got;

    testBroker.sampleMetaIn = [](const char*, const char*, const char* json, const char*, int64_t) { got = json; gate.release(); return BRIDGE_OK; };
    up();
    sample("rt/image", big.c_str(), 1);
    gate.wait();
    COR_CHECK(got == big);
    bridgeDown();
}

COR_TEST(aHostWithoutMeta)
{
    testBroker.abiVersion = 5;
    up();
    sample("rt/a", "1", 1);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleIn dds rt/a 1 1\n");

    testBrokerForget();
    testBroker.abiVersion   = BRIDGE_ABI_VERSION;
    testBroker.sampleMetaIn = nullptr;
    sample("rt/a", "2", 2);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleIn dds rt/a 2 2\n");
    bridgeDown();
}

COR_TEST(anOutboundTopicsOwnSamplesStayOut)
{
    up();
    driver.channelAdd("rt/out",  BridgeChannelTopic, BridgeDirectionOut);
    driver.channelAdd("rt/both", BridgeChannelTopic, BridgeDirectionBoth);
    sample("rt/out",  "1", 1);
    sample("rt/both", "2", 2);
    COR_CHECK(testBrokerAwait("rt/both", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/both 2 " SAMPLE_META(2) " 2\n");
    bridgeDown();
}

COR_TEST(aTopicNobodyWantsIsOfferedOnce)
{
    testBrokerAnswer = BRIDGE_NOT_FOUND;
    up();
    sample("rt/a", "1", 1);
    sample("rt/a", "2", 2);
    sample("rt/b", "3", 3);
    COR_CHECK(testBrokerAwait("rt/b", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleMetaIn dds rt/a 1 " SAMPLE_META(1) " 1\n"
                                    "sampleMetaIn dds rt/b 3 " SAMPLE_META(3) " 3\n");

    // A Channel for it: wanted again, whatever the broker answers. Deleted: offered once more
    testBrokerForget();
    driver.channelAdd("rt/a", BridgeChannelTopic, BridgeDirectionIn);
    sample("rt/a", "4", 4);
    sample("rt/a", "5", 5);
    COR_CHECK(testBrokerAwait("rt/a 5", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "rt/a 4") != nullptr);

    testBrokerForget();
    COR_CHECK_INT(driver.channelDel("rt/a"), BRIDGE_OK);
    COR_CHECK_INT(driver.channelDel("rt/a"), BRIDGE_NOT_FOUND);
    sample("rt/a", "6", 6);
    sample("rt/a", "7", 7);
    sample("rt/c", "8", 8);
    COR_CHECK(testBrokerAwait("rt/c", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "rt/a 6") != nullptr);
    COR_CHECK(strstr(testBrokerSaid(), "rt/a 7") == nullptr);
    bridgeDown();
}

//
// 10000 are kept waiting for the broker; the one after them waits on the Enabler's thread. Nothing is lost, and the order stays
//
COR_TEST(moreSamplesThanTheQueueHolds)
{
    static std::atomic<int>  delivered{0};
    static std::atomic<bool> inOrder{true};
    static std::atomic<int>  added{0};

    testBroker.sampleIn = [](const char*, const char*, const char* json, int64_t)
    {
        if (delivered == 0)
            gate.wait();
        if (atoi(json) != delivered)
            inOrder = false;
        ++delivered;
        return BRIDGE_OK;
    };
    up();

    std::thread enablerThread([]
    {
        for (int ix = 0; ix < 10010; ix++)
        {
            fakeCallbacks.dds.data_notification("rt/a", std::to_string(ix).c_str(), 1);
            ++added;
        }
    });

    COR_CHECK(await([] { return added == 10001; }));   // one is with the broker, 10000 in the queue
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    COR_CHECK_INT(added, 10001);

    gate.release();
    enablerThread.join();
    COR_CHECK(await([] { return delivered == 10010; }));
    COR_CHECK(inOrder);
    bridgeDown();
}

COR_TEST(aCallbackThatWaitsForRoomAtClose)
{
    static std::atomic<int> added{0};

    testBroker.sampleIn = [](const char*, const char*, const char*, int64_t) { gate.wait(); return BRIDGE_OK; };
    up();

    std::thread enablerThread([]
    {
        for (int ix = 0; ix < 10002; ix++)
        {
            fakeCallbacks.dds.data_notification("rt/a", "1", 1);
            ++added;
        }
    });

    COR_CHECK(await([] { return added == 10001; }));
    std::thread closer([] { driver.close(); });
    enablerThread.join();                              // let go, with nothing queued
    gate.release();
    closer.join();
    COR_CHECK_INT(added, 10002);
    bridgeDown();
}



//
// ------------------------------- publish
//

COR_TEST(publishAndItsAnswers)
{
    up();
    COR_CHECK_INT(driver.publish("rt/a", "{\"data\":1}"), BRIDGE_OK);
    COR_CHECK_STR(fakeSaid(), "create domain 7\npublish rt/a {\"data\":1}\n");

    // Refused: a topic that was announced - the value; one that was not - the DDS system
    fakeAnswer = false;
    COR_CHECK_INT(driver.publish("rt/a", "{\"data\":1}"), BRIDGE_ERR);
    fakeCallbacks.dds.topic_notification("rt/a", TopicInfo("T_", "q"));
    COR_CHECK_INT(driver.publish("rt/a", "{\"data\":1}"), BRIDGE_BAD_INPUT);
    bridgeDown();
}

COR_TEST(aTopicAsItWasAnnounced)
{
    TopicInfo topic;

    up();
    COR_CHECK(fakeCallbacks.dds.topic_query("rt/a", topic) == false);
    fakeCallbacks.dds.topic_notification("rt/a", TopicInfo("T_", "reliability: true"));
    COR_CHECK(fakeCallbacks.dds.topic_query("rt/a", topic));
    COR_CHECK_STR(topic.type_name.c_str(), "T_");
    COR_CHECK_STR(topic.serialized_qos.c_str(), "reliability: true");
    bridgeDown();
}



//
// ------------------------------- types
//

static std::string typeBytes(const char* typeName)
{
    std::unique_ptr<const unsigned char[]>  bytes;
    uint32_t                                size = 0;

    if (fakeCallbacks.dds.type_query(typeName, bytes, size) == false)
        return "none";

    return std::string((const char*) bytes.get(), size);
}

static void typeSay(const char* typeName, const std::string& bytes)
{
    fakeCallbacks.dds.type_notification(typeName, "struct T_ {};", (const unsigned char*) bytes.data(), bytes.size(), "{}");
}

COR_TEST(aTypeIsKeptInMemory)
{
    up();
    typeSay("pkg::T_", std::string("a\0b", 3));
    COR_CHECK(typeBytes("pkg::T_") == std::string("a\0b", 3));
    COR_CHECK(typeBytes("pkg::Other_") == "none");
    bridgeDown();
}

static void typesUp()
{
    dir = dirMake();
    std::filesystem::create_directory(dir + "/types");
    COR_CHECK_INT(bridgeUp(config("{ \"typesDirectory\": \"" + dir + "/types\" }")), BRIDGE_OK);
}

COR_TEST(aTypeIsKeptOnDisk)
{
    typesUp();
    typeSay("pkg::msg::dds_::T_", std::string("a\0b", 3));
    COR_CHECK(fileRead(dir + "/types/pkg::msg::dds_::T_.bin") == std::string("a\0b", 3));

    // One from an earlier run: read once, then from memory
    fileWrite(dir + "/types/Old_.bin", "old");
    COR_CHECK_STR(typeBytes("Old_").c_str(), "old");
    fileWrite(dir + "/types/Old_.bin", "changed");
    COR_CHECK_STR(typeBytes("Old_").c_str(), "old");

    COR_CHECK_STR(typeBytes("None_").c_str(), "none");
    fileWrite(dir + "/types/Empty_.bin", "");
    COR_CHECK_STR(typeBytes("Empty_").c_str(), "none");
    std::filesystem::create_directory(dir + "/types/Directory_.bin");
    COR_CHECK_STR(typeBytes("Directory_").c_str(), "none");

    fileWrite(dir + "/types/Half_.bin", "half");
    freadMock = freadHalf;
    COR_CHECK_STR(typeBytes("Half_").c_str(), "none");
    bridgeDown();
}

static size_t fwriteHalf(const void* buf, size_t size, size_t n, FILE* fP)
{
    return __real_fwrite(buf, size, n / 2, fP);
}

static int fcloseFull(FILE* fP)
{
    __real_fclose(fP);
    return EOF;
}

static int filesIn(const std::string& path)
{
    int files = 0;

    for (const auto& entry : std::filesystem::directory_iterator(path))
    {
        (void) entry;
        ++files;
    }

    return files;
}

//
// A disk that is full: half a type is no type. What an earlier run kept stays, and nothing else is left behind
//
COR_TEST(aTypeThatDoesNotFitOnTheDisk)
{
    typesUp();
    fileWrite(dir + "/types/T_.bin", "complete");

    fwriteMock = fwriteHalf;
    typeSay("T_", "abcdefgh");
    typeSay("U_", "abcdefgh");
    fwriteMock = nullptr;
    fcloseMock = fcloseFull;
    typeSay("T_", "abcdefgh");
    fcloseMock = nullptr;

    COR_CHECK_STR(fileRead(dir + "/types/T_.bin").c_str(), "complete");
    COR_CHECK_INT(filesIn(dir + "/types"), 1);
    COR_CHECK_STR(typeBytes("T_").c_str(), "abcdefgh");    // in memory it is there

    typeSay("T_", "abcdefgh");
    COR_CHECK_STR(fileRead(dir + "/types/T_.bin").c_str(), "abcdefgh");

    // A place that a file cannot be moved to
    std::filesystem::create_directories(dir + "/types/D_.bin/x");
    typeSay("D_", "abc");
    COR_CHECK_INT(filesIn(dir + "/types"), 2);
    COR_CHECK_STR(typeBytes("D_").c_str(), "abc");
    bridgeDown();
}

COR_TEST(aTypesDirectoryThatIsNotThere)
{
    COR_CHECK_INT(bridgeUp(config("{ \"typesDirectory\": \"/nowhere/types\" }")), BRIDGE_OK);
    typeSay("T_", "abc");
    COR_CHECK_STR(typeBytes("T_").c_str(), "abc");
    COR_CHECK_STR(typeBytes("U_").c_str(), "none");
    bridgeDown();
}



//
// ------------------------------- services
//

static const char* SERVICES =
    "{ \"services\": { \"add\": { \"entityId\": \"urn:E:1\", \"requestType\": \"Add_Request_\", \"replyType\": \"Add_Response_\" }, \"plain\": {}, \"odd\": 5 },"
    "  \"actions\":  { \"fib\": { \"type\": \"pkg::action::dds_::Fib\" }, \"typeless\": {}, \"odd\": 5 } }";

static void servicesUp()
{
    COR_CHECK_INT(bridgeUp(config(SERVICES)), BRIDGE_OK);
}

static ServiceInfo serviceInfo(const char* request, const char* reply)
{
    return ServiceInfo(TopicInfo(request, "rq"), TopicInfo(reply, "pq"));
}

#define QOS_SERVICE  "reliability: true\ndurability: false\nownership: false\nkeyed: false"
#define QOS_STATUS   "reliability: true\ndurability: true\nownership: false\nkeyed: false"

COR_TEST(theTypesOfAService)
{
    ServiceInfo service;

    servicesUp();
    COR_CHECK(fakeCallbacks.service.service_query("add", service));
    COR_CHECK_STR(service.request.type_name.c_str(), "Add_Request_");
    COR_CHECK_STR(service.reply.type_name.c_str(), "Add_Response_");
    COR_CHECK_STR(service.request.serialized_qos.c_str(), QOS_SERVICE);
    COR_CHECK_STR(service.reply.serialized_qos.c_str(), QOS_SERVICE);

    COR_CHECK(fakeCallbacks.service.service_query("plain", service));      // README: <name>_Request, <name>_Response
    COR_CHECK_STR(service.request.type_name.c_str(), "plain_Request");
    COR_CHECK_STR(service.reply.type_name.c_str(), "plain_Response");

    COR_CHECK(fakeCallbacks.service.service_query("odd", service) == false);
    COR_CHECK(fakeCallbacks.service.service_query("found", service) == false);
    fakeCallbacks.service.service_notification("found", serviceInfo("F_Request_", "F_Response_"));
    COR_CHECK(fakeCallbacks.service.service_query("found", service));
    COR_CHECK_STR(service.request.type_name.c_str(), "F_Request_");
    COR_CHECK_STR(service.reply.type_name.c_str(), "F_Response_");
    bridgeDown();
}

COR_TEST(aServiceThatIsDiscovered)
{
    servicesUp();

    // Not configured: the broker may carry it. Configured: only when a Channel carries it, whichever comes first
    fakeCallbacks.service.service_notification("found", serviceInfo("F_Request_", "F_Response_"));
    COR_CHECK(testBrokerAwait("endpointDiscoveredIn dds found 1\n", 5000));
    fakeCallbacks.service.service_notification("add", serviceInfo("Add_Request_", "Add_Response_"));
    fakeCallbacks.service.service_notification("last", serviceInfo("F_Request_", "F_Response_"));
    COR_CHECK(testBrokerAwait("last", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "add") == nullptr);

    driver.channelAdd("add", BridgeChannelService, BridgeDirectionOut);
    COR_CHECK(testBrokerAwait("endpointDiscoveredIn dds add 1\n", 5000));

    testBrokerForget();
    driver.channelAdd("plain", BridgeChannelService, BridgeDirectionOut);
    fakeCallbacks.service.service_notification("plain", serviceInfo("P", "Q"));
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "endpointDiscoveredIn dds plain 1\n");
    bridgeDown();
}

COR_TEST(aHostThatIsNotToldOfDiscoveries)
{
    testBroker.abiVersion = 7;
    servicesUp();
    fakeCallbacks.service.service_notification("found", serviceInfo("F_Request_", "F_Response_"));
    sample("rt/a", "1", 1);
    COR_CHECK(testBrokerAwait("rt/a", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "found") == nullptr);
    bridgeDown();
}

//
// The text of a time is not known beforehand: requestTime taken out of the line
//
static std::string withoutRequestTime(std::string line)
{
    size_t at = line.find(" 1", line.find("\"}"));

    return line.erase(at, line.find(' ', at + 1) - at);
}

COR_TEST(aRequestAndItsReply)
{
    servicesUp();
    COR_CHECK_INT(driver.serviceInvoke("add", "{\"a\":1}"), BRIDGE_OK);
    COR_CHECK_STR(fakeSaid(), "create domain 7\nrequest 1 add {\"a\":1}\n");

    fakeCallbacks.service.service_reply_notification("add", envelope("rr/addReply", "T_", "{\"sum\":3}").c_str(), 1, 77);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(withoutRequestTime(testBrokerSaid()).c_str(),
                  "replyExchangeIn dds add 0 - request {\"a\":1} {\"requestId\":1,\"ddsDataType\":\"Add_Request_\"}"
                  " reply {\"sum\":3} " REPLY_META(1) " 77\n");

    // The type the DDS system announced goes before the configured one
    testBrokerForget();
    fakeCallbacks.service.service_notification("add", serviceInfo("Real_Request_", "Real_Response_"));
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "{\"a\":2}", 555), BRIDGE_OK);
    fakeCallbacks.service.service_reply_notification("add", "{\"plain\":3}", 2, 78);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(withoutRequestTime(testBrokerSaid()).c_str(),
                  "replyExchangeIn dds add 555 - request {\"a\":2} {\"requestId\":2,\"ddsDataType\":\"Real_Request_\"}"
                  " reply {\"plain\":3} {\"requestId\":2} 78\n");
    bridgeDown();
}

COR_TEST(theTimeARequestWasSent)
{
    static int64_t  sentAt = 0;
    int64_t         before = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    testBroker.replyExchangeIn = [](const char*, const char*, uint64_t, const char*, const char*, const char*, const char*, int64_t requestTime,
                                    const char*, const char*, const char*, int64_t) { sentAt = requestTime; gate.release(); return BRIDGE_OK; };
    servicesUp();
    driver.serviceInvoke("add", "{}");
    int64_t after = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    fakeCallbacks.service.service_reply_notification("add", "{}", 1, 1);
    gate.wait();
    COR_CHECK((sentAt >= before) && (sentAt <= after));
    bridgeDown();
}

//
// The reply may be on the delivery thread before the call that sent the request has returned: it waits for the token
//
COR_TEST(aReplyBeforeTheRequestHasReturned)
{
    servicesUp();
    fakeOnSend = [] { fakeCallbacks.service.service_reply_notification("add", "{}", 1, 1); std::this_thread::sleep_for(std::chrono::milliseconds(50)); };
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "{}", 9), BRIDGE_OK);
    COR_CHECK(testBrokerAwait("replyExchangeIn dds add 9 ", 5000));
    bridgeDown();
}

COR_TEST(aReplyToAnOlderHost)
{
    // ABI 6: with the meta, without the request
    testBroker.abiVersion = 6;
    servicesUp();
    driver.serviceInvokeTracked("add", "{}", 9);
    fakeCallbacks.service.service_reply_notification("add", envelope("r", "T_", "1").c_str(), 1, 5);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "replyMetaIn dds add 9 - reply 1 " REPLY_META(1) " 5\n");

    // ABI 3: the token. A reply nobody waits for has none, and goes as in ABI 2
    testBrokerForget();
    testBroker.abiVersion = 3;
    driver.serviceInvokeTracked("add", "{}", 10);
    fakeCallbacks.service.service_reply_notification("add", envelope("r", "T_", "1").c_str(), 2, 5);
    fakeCallbacks.service.service_reply_notification("add", envelope("r", "T_", "2").c_str(), 2, 6);
    COR_CHECK(testBrokerAwait("sampleQualifiedIn", 5000));
    COR_CHECK_STR(testBrokerSaid(), "replyIn dds add 10 - reply 1 5\nsampleQualifiedIn dds add - reply 2 6\n");

    // ABI 1: no place for a reply
    testBrokerForget();
    testBroker.abiVersion = 1;
    fakeCallbacks.service.service_reply_notification("add", "{}", 3, 5);
    sample("rt/a", "1", 1);
    COR_CHECK(testBrokerAwait("rt/a", 5000));
    COR_CHECK_STR(testBrokerSaid(), "sampleIn dds rt/a 1 1\n");
    bridgeDown();
}

COR_TEST(aRequestThatCannotBeSent)
{
    servicesUp();
    fakeAnswer = false;
    COR_CHECK_INT(driver.serviceInvoke("add", "{}"), BRIDGE_ERR);
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "{}", 9), BRIDGE_ERR);

    // Nothing is remembered of either
    fakeCallbacks.service.service_reply_notification("add", "{}", 2, 5);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "replyMetaIn dds add 0 - reply {} {\"requestId\":2} 5\n");
    bridgeDown();
}

COR_TEST(aRequestIsForgottenAfterTenMinutes)
{
    servicesUp();
    driver.serviceInvokeTracked("add", "{\"a\":1}", 9);
    clockAhead(std::chrono::minutes(5));
    driver.serviceInvokeTracked("add", "{\"a\":2}", 10);
    clockAhead(std::chrono::minutes(6));
    driver.serviceInvokeTracked("add", "{\"a\":3}", 11);

    fakeCallbacks.service.service_reply_notification("add", "{}", 1, 5);
    fakeCallbacks.service.service_reply_notification("add", "{}", 2, 5);
    COR_CHECK(testBrokerAwait("replyExchangeIn dds add 10 - request {\"a\":2}", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "replyMetaIn dds add 0 - reply {} {\"requestId\":1} 5\n") == testBrokerSaid());
    bridgeDown();
}



//
// ------------------------------- the serving side
//

static std::string requests;

static int answer(const char* bridge, const char* endpoint, const char* json, uint64_t requestId, int64_t publishTime)
{
    requests += std::string(bridge) + " " + endpoint + " " + json + " " + std::to_string(requestId) + " " + std::to_string(publishTime) + "\n";
    return BRIDGE_OK;
}

static int answerOther(const char*, const char*, const char*, uint64_t, int64_t)
{
    requests += "other\n";
    return BRIDGE_OK;
}

COR_TEST(aServiceThatIsServed)
{
    const BridgeServer* serverP = nullptr;

    servicesUp();
    serverP = driver.serverIface();

    COR_CHECK_INT(serverP->serviceUnserve("add"), BRIDGE_NOT_FOUND);
    COR_CHECK_INT(serverP->serviceServe("add", answer), BRIDGE_OK);
    fakeCallbacks.service.service_request_notification("add", envelope("rq/addRequest", "T_", "{\"a\":1}").c_str(), 4, 40);
    fakeCallbacks.service.service_request_notification("add", "{\"a\":2}", 5, 50);
    fakeCallbacks.service.service_request_notification("other", "{}", 6, 60);
    COR_CHECK_STR(requests.c_str(), "dds add {\"a\":1} 4 40\ndds add {\"a\":2} 5 50\n");

    COR_CHECK_INT(serverP->serviceReply("add", 4, "{\"sum\":1}"), BRIDGE_OK);
    COR_CHECK_INT(serverP->serviceUnserve("add"), BRIDGE_OK);
    COR_CHECK_STR(fakeSaid(), "create domain 7\nannounce add\nreply 4 add {\"sum\":1}\nrevoke add\n");

    fakeAnswer = false;
    COR_CHECK_INT(serverP->serviceReply("add", 4, "{}"), BRIDGE_NOT_FOUND);
    COR_CHECK_INT(serverP->serviceServe("add", answer), BRIDGE_ERR);
    COR_CHECK_INT(serverP->serviceUnserve("add"), BRIDGE_NOT_FOUND);
    bridgeDown();
}

//
// The Enabler refuses to announce a service twice. The one that serves it goes on doing so
//
COR_TEST(aServiceServedTwice)
{
    servicesUp();
    const BridgeServer* serverP = driver.serverIface();

    COR_CHECK_INT(serverP->serviceServe("add", answer), BRIDGE_OK);
    fakeAnswer = false;
    COR_CHECK_INT(serverP->serviceServe("add", answerOther), BRIDGE_ERR);
    fakeCallbacks.service.service_request_notification("add", "{}", 1, 2);
    COR_CHECK_STR(requests.c_str(), "dds add {} 1 2\n");
    COR_CHECK_INT(serverP->serviceUnserve("add"), BRIDGE_OK);
    bridgeDown();
}



//
// ------------------------------- actions
//

#define UUID_TEXT   "01234567-89ab-cdef-1032-547698badc00"
#define GOAL        " " UUID_TEXT " urn:goal:" UUID_TEXT " "

static UUID goalUuid()
{
    return { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0x00 };
}

static void status(StatusCode code, const char* message, int64_t time)
{
    fakeCallbacks.action.action_status_notification("fib", goalUuid(), code, message, time);
}

static void feedback(const char* json, int64_t time)
{
    fakeCallbacks.action.action_feedback_notification("fib", json, goalUuid(), time);
}

static void result(const char* json, int64_t time)
{
    fakeCallbacks.action.action_result_notification("fib", json, goalUuid(), time);
}

static void goalUp()
{
    servicesUp();
    COR_CHECK_INT(driver.actionGoalSend("fib", "{\"order\":3}", 9), BRIDGE_OK);
}

//
// goalLines - what the broker was told of the goal, once one with 'last' in it has come; the constant part of a line left out
//
static std::string goalLines(const char* last)
{
    COR_CHECK(testBrokerAwait(last, 5000));

    std::string text = testBrokerSaid();
    std::string part = "goalEventPartIn dds fib 9" GOAL;

    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part))
        text.erase(at, part.size());

    return text;
}

static ActionInfo actionInfo(const char* goalType)
{
    ActionInfo info;

    info.goal     = serviceInfo(goalType, "gp");
    info.result   = serviceInfo("rr", "rp");
    info.cancel   = serviceInfo("cr", "cp");
    info.feedback = TopicInfo("f", "fq");
    info.status   = TopicInfo("s", "sq");

    return info;
}

COR_TEST(theTypesOfAnAction)
{
    ActionInfo action;

    servicesUp();
    COR_CHECK(fakeCallbacks.action.action_query("fib", action));
    COR_CHECK_STR(action.goal.request.type_name.c_str(),   "pkg::action::dds_::Fib_SendGoal_Request_");
    COR_CHECK_STR(action.goal.reply.type_name.c_str(),     "pkg::action::dds_::Fib_SendGoal_Response_");
    COR_CHECK_STR(action.result.request.type_name.c_str(), "pkg::action::dds_::Fib_GetResult_Request_");
    COR_CHECK_STR(action.result.reply.type_name.c_str(),   "pkg::action::dds_::Fib_GetResult_Response_");
    COR_CHECK_STR(action.cancel.request.type_name.c_str(), "action_msgs::srv::dds_::CancelGoal_Request_");
    COR_CHECK_STR(action.cancel.reply.type_name.c_str(),   "action_msgs::srv::dds_::CancelGoal_Response_");
    COR_CHECK_STR(action.feedback.type_name.c_str(),       "pkg::action::dds_::Fib_FeedbackMessage_");
    COR_CHECK_STR(action.status.type_name.c_str(),         "action_msgs::msg::dds_::GoalStatusArray_");
    COR_CHECK_STR(action.goal.request.serialized_qos.c_str(), QOS_SERVICE);
    COR_CHECK_STR(action.status.serialized_qos.c_str(), QOS_STATUS);

    COR_CHECK(fakeCallbacks.action.action_query("typeless", action) == false);
    COR_CHECK(fakeCallbacks.action.action_query("odd", action) == false);
    COR_CHECK(fakeCallbacks.action.action_query("found", action) == false);
    fakeCallbacks.action.action_notification("found", actionInfo("pkg::Found_SendGoal_Request_"));
    COR_CHECK(fakeCallbacks.action.action_query("found", action));
    COR_CHECK_STR(action.feedback.type_name.c_str(), "pkg::Found_FeedbackMessage_");
    bridgeDown();
}

COR_TEST(anActionThatIsDiscovered)
{
    servicesUp();
    fakeCallbacks.action.action_notification("found", actionInfo("pkg::Found_SendGoal_Request_"));
    fakeCallbacks.action.action_notification("strange", actionInfo("pkg::Strange_Request_"));
    fakeCallbacks.action.action_notification("short", actionInfo("_SendGoal_Request_"));
    fakeCallbacks.action.action_notification("fib", actionInfo("pkg::Fib_SendGoal_Request_"));
    fakeCallbacks.action.action_notification("last", actionInfo("pkg::Last_SendGoal_Request_"));
    COR_CHECK(testBrokerAwait("last", 5000));
    COR_CHECK_STR(testBrokerSaid(), "endpointDiscoveredIn dds found 2\nendpointDiscoveredIn dds last 2\n");

    testBrokerForget();
    driver.channelAdd("fib", BridgeChannelAction, BridgeDirectionOut);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "endpointDiscoveredIn dds fib 2\n");
    bridgeDown();
}

COR_TEST(aGoalThatSucceeds)
{
    goalUp();
    COR_CHECK_STR(fakeSaid(), "create domain 7\ngoal 0123456789abcdef1032547698badc00 fib {\"order\":3}\n");

    status(StatusCode::ACCEPTED,  "Action goal accepted", 1);
    status(StatusCode::EXECUTING, "running \"it\" \\ \n", 2);
    feedback("{\"seq\":[0,1]}", 3);
    status(StatusCode::SUCCEEDED, "done", 4);
    status(StatusCode::SUCCEEDED, "done", 5);          // repeated: the status topic is durable
    result("{\"seq\":[0,1,1]}", 6);
    result("{\"late\":1}", 7);                         // the goal has had its end
    sample("rt/last", "1", 8);

    COR_CHECK_STR(goalLines("rt/last").c_str(),
                  "1 0 1 ddsActionStatus {\"code\":\"accepted\",\"message\":\"Action goal accepted\"} 1\n"
                  "2 0 1 ddsActionStatus {\"code\":\"executing\",\"message\":\"running \\\"it\\\" \\\\ \"} 2\n"
                  "2 0 2 ddsActionFeedback {\"seq\":[0,1]} 3\n"
                  "4 0 1 ddsActionStatus {\"code\":\"succeeded\",\"message\":\"done\"} 4\n"
                  "4 1 3 ddsActionResult {\"seq\":[0,1,1]} 6\n"
                  "sampleMetaIn dds rt/last 1 " SAMPLE_META(8) " 8\n");
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_NOT_FOUND);
    bridgeDown();
}

COR_TEST(theResultBeforeTheStatus)
{
    goalUp();
    result("{}", 1);
    status(StatusCode::ABORTED, nullptr, 2);
    COR_CHECK_STR(goalLines(" 2\n").c_str(),
                  "0 0 3 ddsActionResult {} 1\n"
                  "6 1 1 ddsActionStatus {\"code\":\"aborted\",\"message\":\"\"} 2\n");
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_NOT_FOUND);
    bridgeDown();
}

COR_TEST(aGoalWithNoResultToCome)
{
    goalUp();
    status(StatusCode::REJECTED, "Action goal rejected", 1);
    COR_CHECK_STR(goalLines(" 1\n").c_str(), "7 1 1 ddsActionStatus {\"code\":\"rejected\",\"message\":\"Action goal rejected\"} 1\n");

    testBrokerForget();
    fakeUuid = goalUuid();
    COR_CHECK_INT(driver.actionGoalSend("fib", "{}", 9), BRIDGE_OK);
    status(StatusCode::ABORTED, "Action goal aborted", 2);
    COR_CHECK_STR(goalLines(" 2\n").c_str(), "6 1 1 ddsActionStatus {\"code\":\"aborted\",\"message\":\"Action goal aborted\"} 2\n");
    bridgeDown();
}

COR_TEST(everyStatusByItsName)
{
    struct { StatusCode code; const char* name; int state; } statusV[] =
    {
        { StatusCode::UNKNOWN,               "unknown",             BridgeGoalUnknown   },
        { StatusCode::ACCEPTED,              "accepted",            BridgeGoalAccepted  },
        { StatusCode::EXECUTING,             "executing",           BridgeGoalExecuting },
        { StatusCode::CANCELING,             "canceling",           BridgeGoalCanceling },
        { StatusCode::CANCEL_REQUEST_FAILED, "cancelRequestFailed", BridgeGoalUnknown   },
        { StatusCode::SUCCEEDED,             "succeeded",           BridgeGoalSucceeded },
        { StatusCode::CANCELED,              "canceled",            BridgeGoalCanceled  },
        { StatusCode::ABORTED,               "aborted",             BridgeGoalAborted   },
        { StatusCode::TIMEOUT,               "timeout",             BridgeGoalFailed    },
        { StatusCode::FAILED,                "failed",              BridgeGoalFailed    }
    };
    uint64_t token = 100;

    servicesUp();
    for (auto& s : statusV)
    {
        std::string line = std::string(" ") + std::to_string(s.state) + " 0 1 ddsActionStatus {\"code\":\"" + s.name + "\",\"message\":\"m\"} 1\n";

        testBrokerForget();
        fakeUuid = goalUuid();
        COR_CHECK_INT(driver.actionGoalSend("fib", "{}", ++token), BRIDGE_OK);
        status(s.code, "m", 1);
        COR_CHECK(testBrokerAwait("\n", 5000));
        COR_CHECK_STR(testBrokerSaid(), ("goalEventPartIn dds fib " + std::to_string(token) + " " UUID_TEXT " urn:goal:" UUID_TEXT + line).c_str());
    }
    bridgeDown();
}

//
// The Enabler hands the answer to a cancel over as a status of the goal; its text says that it is one
//
COR_TEST(theAnswerToACancel)
{
    goalUp();
    status(StatusCode::EXECUTING, "m", 1);
    status(StatusCode::REJECTED, "Action cancel request rejected", 2);
    status(StatusCode::CANCELED, "Action canceled successfully", 3);
    status(StatusCode::CANCELED, "was canceled", 4);
    result("{}", 5);
    COR_CHECK_STR(goalLines(" 5\n").c_str(),
                  "2 0 1 ddsActionStatus {\"code\":\"executing\",\"message\":\"m\"} 1\n"
                  "2 0 1 ddsActionStatus {\"code\":\"cancelRequestFailed\",\"message\":\"Action cancel request rejected\"} 2\n"
                  "3 0 1 ddsActionStatus {\"code\":\"canceling\",\"message\":\"Action canceled successfully\"} 3\n"
                  "5 0 1 ddsActionStatus {\"code\":\"canceled\",\"message\":\"was canceled\"} 4\n"
                  "5 1 3 ddsActionResult {} 5\n");
    bridgeDown();
}

//
// Feedback, statuses and the reply to a cancel travel on topics of their own, and one may overtake another. BridgeBroker.h:
// state is the goal's as of the event - a goal that has ended does not run again, one that is canceling goes on doing so
//
COR_TEST(aGoalsStateDoesNotGoBack)
{
    goalUp();
    status(StatusCode::CANCELED, "Action canceled successfully", 1);
    feedback("1", 2);
    status(StatusCode::CANCELED, "was canceled", 3);
    feedback("2", 4);
    status(StatusCode::CANCELED, "Action canceled successfully", 5);
    status(StatusCode::EXECUTING, "m", 6);
    result("{}", 7);

    COR_CHECK_STR(goalLines(" 7\n").c_str(),
                  "3 0 1 ddsActionStatus {\"code\":\"canceling\",\"message\":\"Action canceled successfully\"} 1\n"
                  "3 0 2 ddsActionFeedback 1 2\n"
                  "5 0 1 ddsActionStatus {\"code\":\"canceled\",\"message\":\"was canceled\"} 3\n"
                  "5 0 2 ddsActionFeedback 2 4\n"
                  "5 0 1 ddsActionStatus {\"code\":\"canceling\",\"message\":\"Action canceled successfully\"} 5\n"
                  "5 0 1 ddsActionStatus {\"code\":\"executing\",\"message\":\"m\"} 6\n"
                  "5 1 3 ddsActionResult {} 7\n");
    bridgeDown();
}

COR_TEST(cancelAGoal)
{
    goalUp();
    COR_CHECK_INT(driver.actionGoalCancel("fib", 8), BRIDGE_NOT_FOUND);
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_OK);
    COR_CHECK(strstr(fakeSaid(), "\ncancel 0123456789abcdef1032547698badc00 fib\n") != nullptr);
    fakeAnswer = false;
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalSend("fib", "{}", 10), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalCancel("fib", 10), BRIDGE_NOT_FOUND);
    bridgeDown();
}

COR_TEST(anEventBeforeTheGoalHasReturned)
{
    servicesUp();
    fakeOnSend = [] { status(StatusCode::ACCEPTED, "m", 1); std::this_thread::sleep_for(std::chrono::milliseconds(50)); };
    COR_CHECK_INT(driver.actionGoalSend("fib", "{}", 9), BRIDGE_OK);
    COR_CHECK_STR(goalLines(" 1\n").c_str(), "1 0 1 ddsActionStatus {\"code\":\"accepted\",\"message\":\"m\"} 1\n");
    bridgeDown();
}

COR_TEST(aGoalOnAnOlderHost)
{
    testBroker.abiVersion = 4;
    goalUp();
    feedback("1", 1);
    COR_CHECK(testBrokerAwait("\n", 5000));
    COR_CHECK_STR(testBrokerSaid(), "goalEventIn dds fib 9" GOAL "2 0 ddsActionFeedback 1 1\n");

    testBrokerForget();
    testBroker.abiVersion = 3;
    feedback("2", 2);
    sample("rt/a", "1", 1);
    COR_CHECK(testBrokerAwait("rt/a", 5000));
    COR_CHECK(strstr(testBrokerSaid(), "goalEvent") == nullptr);
    bridgeDown();
}

//
// A result that never comes: 5 s after the goal's end it is over, for the broker too - also when other things keep arriving
//
COR_TEST(aResultThatNeverComes)
{
    goalUp();
    status(StatusCode::SUCCEEDED, "done", 1);
    COR_CHECK(testBrokerAwait(" 1\n", 5000));
    testBrokerForget();
    clockAhead(std::chrono::seconds(6));
    COR_CHECK_STR(goalLines("\n").c_str(), "4 1 0 - - 0\n");
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_NOT_FOUND);
    bridgeDown();
}

COR_TEST(aResultThatNeverComesOnABusyNetwork)
{
    std::atomic<bool> stop{false};

    testBroker.sampleMetaIn = [](const char*, const char*, const char*, const char*, int64_t) { return BRIDGE_OK; };
    goalUp();
    status(StatusCode::SUCCEEDED, "done", 1);
    COR_CHECK(testBrokerAwait(" 1\n", 5000));
    testBrokerForget();

    std::thread publisher([&] { while (stop == false) { sample("rt/a", "1", 1); std::this_thread::sleep_for(std::chrono::milliseconds(5)); } });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    clockAhead(std::chrono::seconds(6));
    COR_CHECK_STR(goalLines("\n").c_str(), "4 1 0 - - 0\n");
    stop = true;
    publisher.join();
    bridgeDown();
}

//
// The server is gone and says nothing any more. The broker lets go of a goal after an hour; the plugin after two
//
COR_TEST(aGoalWhoseServerIsGone)
{
    goalUp();
    status(StatusCode::EXECUTING, "m", 1);
    COR_CHECK(testBrokerAwait(" 1\n", 5000));
    testBrokerForget();

    clockAhead(std::chrono::minutes(119));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_OK);
    clockAhead(std::chrono::minutes(2));
    COR_CHECK(await([] { return driver.actionGoalCancel("fib", 9) == BRIDGE_NOT_FOUND; }));
    COR_CHECK_STR(testBrokerSaid(), "");
    bridgeDown();
}

//
// The broker stores an event, and that may take time: a goal to another action is not kept waiting for it
//
COR_TEST(aGoalWhileTheBrokerStoresAnEvent)
{
    static std::atomic<bool> sent{false};

    testBroker.goalEventPartIn = [](const char*, const char*, uint64_t, const char*, const char*, int, bool, int, const char*, const char*, int64_t)
    {
        gate.wait();
        return BRIDGE_OK;
    };
    goalUp();
    feedback("1", 1);
    COR_CHECK(gate.someoneWaits());

    std::thread requester([] { sent = (driver.actionGoalSend("other", "{}", 10) == BRIDGE_OK); });
    COR_CHECK(await([] { return sent.load(); }));
    gate.release();
    requester.join();
    bridgeDown();
}



//
// ------------------------------- the Enabler's log
//

//
// Fast DDS's Log::Kind: Error 0, Warning 1, Info 2 - the Enabler hands it over as it is
//
COR_TEST(theSeverityOfALogMessage)
{
    up();
    fakeCallbacks.log("f.cpp", 1, "f", eprosima::fastdds::dds::Log::Kind::Error,   "an error");
    fakeCallbacks.log("f.cpp", 1, "f", eprosima::fastdds::dds::Log::Kind::Warning, "a warning");
    fakeCallbacks.log("f.cpp", 1, "f", eprosima::fastdds::dds::Log::Kind::Info,    "information");
    COR_CHECK_STR(testBrokerSaid(), "log 0 an error\nlog 1 a warning\nlog 2 information\n");
    bridgeDown();
}

COR_TEST(aRepeatedMessageOnceAMinute)
{
    up();
    for (int ix = 0; ix < 5; ix++)
        fakeCallbacks.log("f.cpp", 1, "f", 1, "again");
    fakeCallbacks.log("f.cpp", 1, "g", 1, "again");    // from another function: another message
    COR_CHECK_STR(testBrokerSaid(), "log 1 again\nlog 1 again\n");

    testBrokerForget();
    clockAhead(std::chrono::seconds(61));
    fakeCallbacks.log("f.cpp", 1, "f", 1, "again");
    fakeCallbacks.log("f.cpp", 1, "g", 1, "again");
    COR_CHECK_STR(testBrokerSaid(), "log 1 again (4 more like it in the last minute, not logged)\nlog 1 again\n");

    // Many different ones: at the thousandth the counting starts anew
    testBrokerForget();
    for (int ix = 0; ix < 1000; ix++)
        fakeCallbacks.log("f.cpp", 1, "f", 1, std::to_string(ix).c_str());
    testBrokerForget();
    fakeCallbacks.log("f.cpp", 1, "f", 1, "again");
    COR_CHECK_STR(testBrokerSaid(), "log 1 again\n");
    bridgeDown();
}

COR_TEST(theFirewallSaidInWords)
{
    up();
    fakeCallbacks.log("f.cpp", 1, "send", 1, "Operation not permitted");
    COR_CHECK(strncmp(testBrokerSaid(), "log 1 dds: a UDP send refused by this machine's firewall (EPERM)", 64) == 0);
    testBrokerForget();
    fakeCallbacks.log(nullptr, 0, nullptr, 1, nullptr);
    COR_CHECK_STR(testBrokerSaid(), "log 1 \n");
    bridgeDown();
}



//
// ------------------------------- the inventory
//

static std::string inventory(int timeoutMs, int expected = BRIDGE_OK)
{
    char* json      = nullptr;
    char  err[128]  = "";

    COR_CHECK_INT(driver.inventory(nullptr, 0, timeoutMs, &json, err, sizeof(err)), expected);

    if (json == nullptr)
        return err;

    std::string text = json;
    free(json);

    // discoveredAt: a time, which the test does not know
    COR_CHECK(text.compare(0, 19, "{\"discoveredAt\":\"20") == 0);
    return "{" + text.substr(text.find(',') + 1);
}

COR_TEST(theInventoryOfASilentNetwork)
{
    up();
    COR_CHECK_STR(inventory(-1).c_str(), "{\"settled\":false,\"topics\":[],\"services\":[],\"actions\":[],\"types\":{}}");
    COR_CHECK_STR(inventory(20).c_str(), "{\"settled\":false,\"topics\":[],\"services\":[],\"actions\":[],\"types\":{}}");

    clockAhead(std::chrono::milliseconds(2900));       // quiet for 3 s in less than 100 ms
    COR_CHECK_STR(inventory(5000).c_str(), "{\"settled\":true,\"topics\":[],\"services\":[],\"actions\":[],\"types\":{}}");

    char  err[128];
    char* json = nullptr;
    COR_CHECK_INT(driver.inventory("rt/a", 0, 0, &json, err, sizeof(err)), BRIDGE_NOT_FOUND);
    COR_CHECK_STR(err, "the DDS inventory is flat - there is no 'rt/a' to start from");
    bridgeDown();
}

COR_TEST(theInventoryOfWhatWasAnnounced)
{
    servicesUp();
    fakeCallbacks.dds.topic_notification("rt/b", TopicInfo("T_", "a\nb"));
    fakeCallbacks.dds.topic_notification("rt/a", TopicInfo("U_", ""));
    fakeCallbacks.service.service_notification("add", serviceInfo("Q", "P"));
    fakeCallbacks.action.action_notification("fib", actionInfo("G"));

    const unsigned char* bytes = (const unsigned char*) "x";
    fakeCallbacks.dds.type_notification("A_", "struct A_ { string s; };\n", bytes, 1, "not JSON");
    fakeCallbacks.dds.type_notification("B_", nullptr, bytes, 1, "{\"s\":\"\",\"n\":0}");
    fakeCallbacks.dds.type_notification("C_", "i", bytes, 1, nullptr);

    COR_CHECK_STR(inventory(0).c_str(),
                  "{\"settled\":false,"
                  "\"topics\":[{\"name\":\"rt/a\",\"type\":\"U_\",\"qos\":\"\"},{\"name\":\"rt/b\",\"type\":\"T_\",\"qos\":\"a\\nb\"}],"
                  "\"services\":[{\"name\":\"add\",\"request\":{\"type\":\"Q\",\"qos\":\"rq\"},\"reply\":{\"type\":\"P\",\"qos\":\"pq\"}}],"
                  "\"actions\":[{\"name\":\"fib\","
                  "\"goal\":{\"request\":{\"type\":\"G\",\"qos\":\"rq\"},\"reply\":{\"type\":\"gp\",\"qos\":\"pq\"}},"
                  "\"result\":{\"request\":{\"type\":\"rr\",\"qos\":\"rq\"},\"reply\":{\"type\":\"rp\",\"qos\":\"pq\"}},"
                  "\"cancel\":{\"request\":{\"type\":\"cr\",\"qos\":\"rq\"},\"reply\":{\"type\":\"cp\",\"qos\":\"pq\"}},"
                  "\"feedback\":{\"type\":\"f\",\"qos\":\"fq\"},\"status\":{\"type\":\"s\",\"qos\":\"sq\"}}],"
                  "\"types\":{\"A_\":{\"idl\":\"struct A_ { string s; };\\n\"},\"B_\":{\"sample\":{\"s\":\"\",\"n\":0}},\"C_\":{\"idl\":\"i\"}}}");
    bridgeDown();
}

//
// Big, and with every character JSON escapes: the answer is JSON, and says what was announced
//
COR_TEST(theInventoryIsJson)
{
    std::string idl(200000, 'i');
    std::string name = "rt/\"q\"\\\t";

    up();
    fakeCallbacks.dds.topic_notification(name.c_str(), TopicInfo("T_", ""));
    fakeCallbacks.dds.type_notification("T_", idl.c_str(), (const unsigned char*) "x", 1, "{}");

    std::string text = inventory(0);
    CorAlloc    kalloc;
    CorJson     corJson;
    char        buf[1024];

    corAllocBufferInit(&kalloc, buf, sizeof(buf), 64 * 1024, nullptr, "test");

    CorNode* treeP  = corJsonParse(corJsonCreate(&corJson, &kalloc), (char*) text.data());
    CorNode* typesP = (treeP  != nullptr) ? corTreeLookup(treeP, "types") : nullptr;
    CorNode* typeP  = (typesP != nullptr) ? corTreeLookup(typesP, "T_")   : nullptr;

    if (COR_CHECK(typeP != nullptr) == true)
    {
        COR_CHECK_STR(corTreeLookup(corTreeLookup(treeP, "topics")->value.head, "name")->value.s, name.c_str());
        COR_CHECK(idl == corTreeLookup(typeP, "idl")->value.s);
    }

    corAllocBufferReset(&kalloc, true);
    bridgeDown();
}

static void* noMemory(size_t)
{
    return nullptr;
}

COR_TEST(noMemoryForTheInventory)
{
    up();
    mallocMock = noMemory;
    std::string err = inventory(0, BRIDGE_ERR);
    mallocMock = nullptr;
    COR_CHECK(err.compare(0, 15, "out of memory (") == 0);
    bridgeDown();
}



// -----------------------------------------------------------------------------
//
// What a DDS participant, or a request, can send to do harm
//

//
// The name of a type is the participant's to choose: no file is written, or read, outside the types directory
//
COR_TEST(aTypeNamedAsAPath)
{
    typesUp();
    typeSay("../outside", "abc");
    typeSay("T/../../outside", "abc");
    typeSay((dir + "/outside").c_str(), "abc");
    COR_CHECK(std::filesystem::exists(dir + "/outside.bin") == false);
    COR_CHECK_INT(filesIn(dir + "/types"), 0);
    COR_CHECK_STR(typeBytes("../outside").c_str(), "abc");           // in memory it is a name like any other

    fileWrite(dir + "/secret.bin", "secret");
    COR_CHECK_STR(typeBytes("../secret").c_str(), "none");
    bridgeDown();
}

//
// The Enabler throws on a payload that its JSON library refuses
//
COR_TEST(anEnablerThatThrows)
{
    servicesUp();
    COR_CHECK_INT(driver.serverIface()->serviceServe("add", answer), BRIDGE_OK);
    COR_CHECK_INT(driver.actionGoalSend("fib", "{}", 9), BRIDGE_OK);
    fakeOnSend = [] { throw std::runtime_error("invalid UTF-8 byte"); };

    COR_CHECK_INT(driver.publish("rt/a", "{}"), BRIDGE_ERR);
    COR_CHECK_INT(driver.serviceInvoke("add", "{}"), BRIDGE_ERR);
    COR_CHECK_INT(driver.serviceInvokeTracked("add", "{}", 5), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalSend("fib", "{}", 10), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalCancel("fib", 9), BRIDGE_ERR);
    COR_CHECK_INT(driver.actionGoalCancel("fib", 10), BRIDGE_NOT_FOUND);
    COR_CHECK(driver.serverIface()->serviceReply("add", 1, "{}") != BRIDGE_OK);
    COR_CHECK(driver.serverIface()->serviceServe("other", answer) != BRIDGE_OK);
    COR_CHECK_INT(driver.serverIface()->serviceUnserve("add"), BRIDGE_OK);

    fakeOnSend = nullptr;
    COR_CHECK_INT(driver.serviceInvoke("add", "{}"), BRIDGE_OK);
    bridgeDown();
}

//
// 64 MiB wait for the broker, however few samples that is: one with the broker, four in the queue, the sixth waits
//
COR_TEST(bigSamplesFillTheQueue)
{
    static std::atomic<int> delivered{0};
    static std::atomic<int> added{0};

    testBroker.sampleIn = [](const char*, const char*, const char*, int64_t)
    {
        gate.wait();
        ++delivered;
        return BRIDGE_OK;
    };
    up();

    std::thread enablerThread([]
    {
        std::string json(16 * 1024 * 1024, '1');

        for (int ix = 0; ix < 8; ix++)
        {
            fakeCallbacks.dds.data_notification("rt/a", json.c_str(), 1);
            ++added;
            if (ix == 0)
                gate.someoneWaits();
        }
    });

    COR_CHECK(await([] { return added == 5; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    COR_CHECK_INT(added, 5);
    gate.release();
    enablerThread.join();
    COR_CHECK(await([] { return delivered == 8; }));
    bridgeDown();
}

//
// queueFill - the broker keeps the first sample, and the queue behind it is full: <first>, then samples
//
static void queueFill(std::function<void()> first)
{
    testBroker.sampleMetaIn = [](const char*, const char*, const char*, const char*, int64_t)
    {
        gate.wait();
        return BRIDGE_OK;
    };
    sample("rt/a", "1", 1);
    COR_CHECK(gate.someoneWaits());
    first();
    for (int ix = 1; ix < 10000; ix++)
        fakeCallbacks.dds.data_notification("rt/a", "1", 1);
}

//
// A request sends while the queue is full: the Enabler's thread has the Enabler's lock and waits for room, the request has
// the lock of the goals (or of the requests) and waits for the Enabler's, the delivery thread waits for the request's
//
static void sendWithAFullQueue(std::function<void()> first, std::function<int()> send)
{
    static std::atomic<bool> locked;
    static std::atomic<bool> sending;
    static std::atomic<int>  sent;

    locked  = false;
    sending = false;
    sent    = -1000;
    queueFill(first);

    std::thread enablerThread([]
    {
        std::lock_guard<std::recursive_mutex> guard(fakeMutex);

        locked = true;
        await([] { return sending.load(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));      // the request is at the lock
        for (int ix = 0; ix < 5; ix++)
            fakeCallbacks.dds.data_notification("rt/a", "1", 1);
    });
    COR_CHECK(await([] { return locked.load(); }));

    std::thread requester([send]
    {
        sending = true;
        sent    = send();
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    gate.release();
    COR_CHECK(await([] { return sent != -1000; }));
    COR_CHECK_INT(sent, BRIDGE_OK);
    enablerThread.join();
    requester.join();
}

COR_TEST(aGoalIsSentWhileTheQueueIsFull)
{
    goalUp();
    sendWithAFullQueue([] { feedback("1", 1); }, [] { return driver.actionGoalSend("fib", "{}", 10); });
    bridgeDown();
}

COR_TEST(aRequestIsSentWhileTheQueueIsFull)
{
    servicesUp();
    sendWithAFullQueue([] { fakeCallbacks.service.service_reply_notification("add", "{}", 77, 1); },
                       [] { return driver.serviceInvoke("add", "{}"); });
    bridgeDown();
}

//
// A Channel is added while the queue is full: the broker does that from inside a report too, on the thread that empties the queue
//
COR_TEST(aServiceIsCarriedWhileTheQueueIsFull)
{
    static std::atomic<int> added{-1000};

    servicesUp();
    fakeCallbacks.service.service_notification("add", serviceInfo("Add_Request_", "Add_Response_"));
    queueFill([] { fakeCallbacks.dds.data_notification("rt/a", "1", 1); });
    std::thread broker([] { added = driver.channelAdd("add", BridgeChannelService, BridgeDirectionOut); });
    COR_CHECK(await([] { return added == BRIDGE_OK; }));
    gate.release();
    broker.join();
    bridgeDown();
}
