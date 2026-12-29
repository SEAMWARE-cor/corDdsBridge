#ifndef TEST_FAKEENABLER_HPP_
#define TEST_FAKEENABLER_HPP_

//
// FILE            fakeEnabler.hpp
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// fakeEnabler - the DDS Enabler, played by the test program: no participant, no DDS traffic
//
// It defines create_dds_enabler and the functions of DDSEnabler that the plugin calls, and the test program does not link
// libddsenabler. The configuration is still read by the Enabler's own reader (libddsenabler_yaml).
//
// Every call the plugin makes is written down, a line each: "publish rt/a {\"data\":1}". What the DDS system says is the
// test's to say, through fakeCallbacks - the functions the plugin gave the Enabler:
//
//   fakeCallbacks.dds.data_notification("rt/a", "{...}", 1000);
//
#include <atomic>                                      // std::atomic
#include <functional>                                  // std::function
#include <mutex>                                       // std::recursive_mutex

#include <cpp_utils/ReturnCode.hpp>                    // ReturnCode
#include <ddsenabler/CallbackSet.hpp>                  // CallbackSet
#include <ddsenabler_participants/rpc/RpcTypes.hpp>    // UUID



extern eprosima::ddsenabler::CallbackSet  fakeCallbacks;     // what the plugin handed over

extern bool                               fakeCreateAnswer;  // create_dds_enabler's
extern bool                               fakeAnswer;        // every other call's
extern std::atomic<int>                   fakeReloadAnswer;  // reload_configuration's, a ReturnCode
extern std::atomic<const char*>           fakeReloadThrow;   // reload_configuration throws this, if not NULL

extern uint64_t                           fakeRequestId;     // the next request's id; each request takes one
extern eprosima::ddsenabler::participants::UUID  fakeUuid;   // the next goal's; its last byte is incremented per goal

extern std::function<void()>              fakeOnCreate;      // inside create_dds_enabler, the callbacks known
extern std::function<void()>              fakeOnSend;        // inside a call that sends, before it returns
extern std::function<void()>              fakeOnClose;       // as the Enabler is destroyed
extern std::atomic<bool>                  fakeAlive;         // an Enabler exists

//
// The lock the Enabler holds in every callback of its reception side, and takes in every call that sends
//
extern std::recursive_mutex               fakeMutex;

extern const char*  fakeSaid();                              // the calls so far, "" for none
extern void         fakeForget();
extern bool         fakeAwait(const char* text, int timeoutMs);

#endif  // TEST_FAKEENABLER_HPP_
