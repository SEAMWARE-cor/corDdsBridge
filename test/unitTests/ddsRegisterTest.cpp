//
// FILE            ddsRegisterTest.cpp
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <cstddef>                                     // offsetof
#include <cstdlib>                                     // calloc, free

#include "ddsBridge.hpp"                               // BridgeDriver
#include "version.h"                                   // CORDDSBRIDGE_VERSION

extern "C"
{
#include "corBase/corUnitTest.h"                       // COR_TEST, COR_CHECK

void bridgeRegister(BridgeDriver* driverP);
}



//
// The slots each revision of the contract added that this plugin fills in
//
COR_TEST(everySlotOfToday)
{
    BridgeDriver driver = {};

    driver.abiVersion = BRIDGE_ABI_VERSION;
    bridgeRegister(&driver);

    COR_CHECK_INT(driver.abiVersion, BRIDGE_ABI_VERSION);
    COR_CHECK_STR(driver.alias, "dds");
    COR_CHECK_STR(driver.version, CORDDSBRIDGE_VERSION);
    COR_CHECK(driver.args == nullptr);
    COR_CHECK(driver.init                 != nullptr);
    COR_CHECK(driver.close                != nullptr);
    COR_CHECK(driver.channelAdd           != nullptr);
    COR_CHECK(driver.channelDel           != nullptr);
    COR_CHECK(driver.publish              != nullptr);
    COR_CHECK(driver.versionInfo          != nullptr);
    COR_CHECK(driver.serviceInvoke        != nullptr);
    COR_CHECK(driver.serverIface          != nullptr);
    COR_CHECK(driver.serviceInvokeTracked != nullptr);
    COR_CHECK(driver.actionGoalSend       != nullptr);
    COR_CHECK(driver.actionGoalCancel     != nullptr);
    COR_CHECK(driver.inventory            != nullptr);

    // What the plugin does not do stays NULL, which is how the broker sees it
    COR_CHECK(driver.channelAddInfo == nullptr);
    COR_CHECK(driver.notify         == nullptr);
}



//
// An older host's struct ends where its revision did: it is given in a block of exactly that size, for the sanitizer and
// valgrind to see a write past it. abiVersion 0 is a host from before the field was the host's to fill: revision 1.
//
static BridgeDriver* hostOf(int abiVersion, size_t size)
{
    BridgeDriver* driverP = (BridgeDriver*) calloc(1, size);

    driverP->abiVersion = abiVersion;
    bridgeRegister(driverP);
    COR_CHECK_INT(driverP->abiVersion, BRIDGE_ABI_VERSION);
    COR_CHECK(driverP->publish != nullptr);
    COR_CHECK(driverP->versionInfo != nullptr);

    return driverP;
}

COR_TEST(anOlderHostsStructIsNotWrittenPast)
{
    free(hostOf(0, offsetof(BridgeDriver, serviceInvoke)));
    free(hostOf(1, offsetof(BridgeDriver, serviceInvoke)));
    free(hostOf(2, offsetof(BridgeDriver, serviceInvokeTracked)));
    free(hostOf(3, offsetof(BridgeDriver, actionGoalSend)));

    BridgeDriver* driverP = hostOf(4, offsetof(BridgeDriver, inventory));
    COR_CHECK(driverP->actionGoalSend   != nullptr);
    COR_CHECK(driverP->actionGoalCancel != nullptr);
    free(driverP);

    driverP = hostOf(13, sizeof(BridgeDriver));
    COR_CHECK(driverP->inventory == nullptr);
    free(driverP);
}
