#ifndef TEST_MOCKS_H_
#define TEST_MOCKS_H_

//
// FILE            mocks.h
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The functions of the system that a unit test can replace (corBase corUnitTest.h, COR_MOCK) - one line each, the makefile reads them
//
#include <pthread.h>                                  // pthread_cond_t, pthread_mutex_t
#include <stdio.h>                                    // FILE
#include <stdlib.h>                                   // size_t
#include <time.h>                                     // clockid_t, struct timespec

#include "corBase/corUnitTest.h"                      // COR_MOCK

COR_MOCK(void*, malloc, (size_t size), (size))
COR_MOCK(size_t, fread, (void* buf, size_t size, size_t n, FILE* fP), (buf, size, n, fP))
COR_MOCK(size_t, fwrite, (const void* buf, size_t size, size_t n, FILE* fP), (buf, size, n, fP))
COR_MOCK(int, fclose, (FILE* fP), (fP))

//
// The clock the plugin measures time with: std::chrono::steady_clock::now(), by the name the linker knows - a time_point is
// one 64-bit integer, nanoseconds, and is returned as one. And the wait whose deadline is a time of that clock.
//
COR_MOCK(long, _ZNSt6chrono3_V212steady_clock3nowEv, (void), ())
COR_MOCK(int, pthread_cond_clockwait, (pthread_cond_t* condP, pthread_mutex_t* mutexP, clockid_t clock, const struct timespec* untilP), (condP, mutexP, clock, untilP))

#endif  // TEST_MOCKS_H_
