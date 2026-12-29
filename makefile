#
# FILE            makefile
#
# AUTHOR          Ken Zangelin
#
# Copyright 2026 Seamware
# SPDX-License-Identifier: Apache-2.0
#
# corDdsBridge is a PLUGIN, and it is built on its own - never from the corLibs
# umbrella. The eProsima stack it links is 21.4 MiB across nine libraries,
# roughly five times the whole broker, and putting it in COR_DIRS would make all
# of that a hard dependency of every coraine clone. That is the precise thing
# the plugin decision exists to prevent.
#
# It is also the only C++ in the stack, for a reason that is not stylistic: the
# DDS Enabler's API takes std::string and std::shared_ptr, which no amount of
# declaring mangled symbols reaches from C.
#
#
# Whether to build at all is a CONFIGURATION decision, not a question of which
# list this repo appears in.
#
#   auto  (default) build if the DDS Enabler is installed, and say so either way
#   ON             build, and fail loudly if it is not there
#   OFF            do not build
#
# auto exists because the umbrella walks every sibling repo and a developer
# without the eProsima stack must still get a working build - but it PRINTS what
# it decided. A build that quietly produces nothing is how a plugin stops
# existing without anybody noticing.
#
COR_BRIDGE_DDS ?= auto

DDS_HEADER     = /usr/local/include/ddsenabler/DDSEnabler.hpp
DDS_LIB        = /usr/local/lib/libddsenabler.so

#
# nlohmann/json is a TRANSITIVE build dependency, not ours: the Enabler's own
# public header ddsenabler_participants/Writer.hpp includes <nlohmann/json.hpp>,
# so anything compiling against the Enabler needs it present. Nothing here uses
# it directly, which is exactly why its absence is confusing - the error names a
# file in /usr/local/include that we did not write.
#
# Debian/Ubuntu: nlohmann-json3-dev
#
DDS_JSON_HEADER = /usr/include/nlohmann/json.hpp

#
# And the same story again: ddspipe_yaml/Yaml.hpp includes <yaml-cpp/yaml.h>.
# Found by a docker build that had nlohmann and not this one, and failed with
# a fatal error naming ddspipe_yaml. Linked too (-lyaml-cpp): init builds the
# Enabler's configuration as a YAML node itself (moduleToYaml).
#
# Debian/Ubuntu: libyaml-cpp-dev
#
DDS_YAML_HEADER = /usr/include/yaml-cpp/yaml.h

ifeq ($(COR_BRIDGE_DDS),auto)
  ifeq ($(and $(wildcard $(DDS_HEADER)),$(wildcard $(DDS_LIB)),$(wildcard $(DDS_JSON_HEADER)),$(wildcard $(DDS_YAML_HEADER))),)
    COR_BRIDGE_DDS := OFF
    DDS_SKIP_REASON := the DDS Enabler is not installed
  else
    COR_BRIDGE_DDS := ON
  endif
endif

PLUGIN        = dds.so
CXX           = g++
#
# The directory the sibling repos live in, which is simply the parent: this repo
# sits beside corBridge on a workstation (~/git/...) and beside it on a CI
# runner (<workspace>/stack/...) alike. It was $(HOME)/git, which is true of
# exactly one of those and failed on the other with "corBridge/BridgeDriver.h:
# No such file or directory".
#
COR_LIBS     ?= ..
PLUGIN_DIR   ?= /opt/seamware/plugins/bridge

INCLUDE       = -I$(COR_LIBS) -I/usr/local/include
CXXFLAGS      = -std=c++17 -O2 -Wall -Werror -fPIC $(INCLUDE) -MMD -MP

#
# BUILD - debug (the default) or release, as every cor lib; corLibs passes it down.
# Traces (COR_T) are compiled in for a debug build only - see corLog.h. A dds.so
# built without them answers no trace level at all.
#
BUILD        ?= debug

ifeq ($(BUILD),debug)
CXXFLAGS     += -DCOR_T_ON
endif

#
# The broker is linked rdynamic, so corLog and the rest resolve from the running
# process at dlopen. Only the transport's own libraries are linked here.
#
LDFLAGS       = -L/usr/local/lib
LIBS          = -lddsenabler -lddsenabler_participants -lddsenabler_yaml \
                -lddspipe_core -lddspipe_participants -lddspipe_yaml \
                -lcpp_utils -lfastdds -lfastcdr -lyaml-cpp -lpthread

SOURCES       = ddsBridge.cpp ddsRegister.cpp
OBJS          = $(SOURCES:.cpp=.o)
DEPS          = $(SOURCES:.cpp=.d)

ifeq ($(COR_BRIDGE_DDS),OFF)

all install di ci clean unit unit-san unit-tsan unit-valgrind coverage:
	@echo "corDdsBridge: not built$(if $(DDS_SKIP_REASON), - $(DDS_SKIP_REASON))"
	@echo "corDdsBridge: build it with  make COR_BRIDGE_DDS=ON"

else

all: ddsCheck $(PLUGIN)

#
# ON means somebody asked for it, so a missing dependency is an error and not a
# reason to carry on quietly.
#
ddsCheck:
	@test -f $(DDS_HEADER) || { echo "corDdsBridge: $(DDS_HEADER) not found - the DDS Enabler must be installed"; exit 1; }
	@test -f $(DDS_LIB)    || { echo "corDdsBridge: $(DDS_LIB) not found - the DDS Enabler must be installed"; exit 1; }
	@test -f $(DDS_JSON_HEADER) || { echo "corDdsBridge: $(DDS_JSON_HEADER) not found - the Enabler's own headers include <nlohmann/json.hpp> (apt: nlohmann-json3-dev)"; exit 1; }
	@test -f $(DDS_YAML_HEADER) || { echo "corDdsBridge: $(DDS_YAML_HEADER) not found - the Enabler's own headers include <yaml-cpp/yaml.h> (apt: libyaml-cpp-dev)"; exit 1; }

$(PLUGIN): $(OBJS)
	$(CXX) -shared $(OBJS) -o $(PLUGIN) $(LDFLAGS) $(LIBS) -Wl,-rpath,/usr/local/lib

#
# The objects sit beside the sources, one flavour at a time: .flags holds the
# compile line they were built with, and a different one (BUILD=release after a
# debug build) rebuilds them instead of installing the other flavour's.
#
.flags: FORCE
	@echo '$(CXXFLAGS)' | cmp -s - $@ || echo '$(CXXFLAGS)' > $@

FORCE:

%.o: %.cpp .flags
	$(CXX) $(CXXFLAGS) -c $< -o $@

#
# install - a NEW file, renamed over the installed one: never `cp` onto it. cp rewrites the file in
# place (the same inode), and a running broker has the plugin mapped (dlopen) - its code changes under
# the broker, which dies of SIGSEGV or SIGILL within seconds. The rename leaves a running broker the
# old file; its next start loads the new one.
#
install: all
	mkdir -p $(PLUGIN_DIR)
	cp -p $(PLUGIN) $(PLUGIN_DIR)/.$(PLUGIN).new && mv -f $(PLUGIN_DIR)/.$(PLUGIN).new $(PLUGIN_DIR)/$(PLUGIN)

di: install
ci: clean install

#
# The unit tests - test/unitTests/<source>Test.cpp, one per source file. The broker's side of the contract is played by
# corBridge's bridgeTestBroker.c, the DDS Enabler by fakeEnabler.cpp: no DDS participant is made, nothing goes on the network.
# The runner is every cor library's, corBase's corUnitTest.c. test/unitTests/mocks.h names the system's functions that a test
# can replace: the linker sends the calls to them.
# They need the Enabler's headers and libraries, as the plugin does, and the cor libs as siblings, built (corLibs' bootstrap.sh).
#
# unit            build and run them; T="<text> ..." - only those with the text in their name
# unit-san        under the address and undefined-behaviour sanitizers
# unit-tsan       under the thread sanitizer
# unit-valgrind   under valgrind: an error or a leak fails the test it is in
# coverage        the lines of each source file, and how many of them the unit tests ran
#
UNIT_DIR      ?= obj/unit
UNIT_CFLAGS   ?= -DCOR_T_ON -U_FORTIFY_SOURCE
UNIT_TEST      = $(UNIT_DIR)/unitTest
UNIT_SOURCES   = $(wildcard test/unitTests/*.cpp) $(wildcard test/unitTests/*.c)
UNIT_OBJECTS   = $(SOURCES:%.cpp=$(UNIT_DIR)/%.o) $(patsubst %,$(UNIT_DIR)/%.o,$(basename $(UNIT_SOURCES))) \
                 $(UNIT_DIR)/corUnitTest.o $(UNIT_DIR)/bridgeTestBroker.o
UNIT_LIBS      = $(foreach l,corJson corTree corAlloc corLog corHash corBase,$(COR_LIBS)/$(l)/lib$(l).a) \
                 $(LDFLAGS) $(filter-out -lddsenabler,$(LIBS)) -Wl,-rpath,/usr/local/lib -lm
UNIT_MOCKS     = $(shell awk -F', *' '/^COR_MOCK/ { print $$2 }' test/unitTests/mocks.h)
CFLAGS         = -std=gnu11 -O2 -Wall -Werror $(INCLUDE) -MMD -MP

$(UNIT_DIR)/.flags: FORCE
	@mkdir -p $(@D)
	@echo '$(CXX) $(CXXFLAGS) $(UNIT_CFLAGS)' | cmp -s - $@ || echo '$(CXX) $(CXXFLAGS) $(UNIT_CFLAGS)' > $@

$(UNIT_DIR)/%.o: %.cpp $(UNIT_DIR)/.flags
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $(UNIT_CFLAGS) -c $< -o $@

$(UNIT_DIR)/%.o: %.c $(UNIT_DIR)/.flags
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(UNIT_CFLAGS) -c $< -o $@

$(UNIT_DIR)/corUnitTest.o: $(COR_LIBS)/corBase/corUnitTest.c $(UNIT_DIR)/.flags
	$(CC) $(CFLAGS) $(UNIT_CFLAGS) -D_GNU_SOURCE -c $< -o $@

$(UNIT_DIR)/bridgeTestBroker.o: $(COR_LIBS)/corBridge/bridgeTestBroker.c $(UNIT_DIR)/.flags
	$(CC) $(CFLAGS) $(UNIT_CFLAGS) -c $< -o $@

$(UNIT_TEST): $(UNIT_OBJECTS)
	$(CXX) $(UNIT_CFLAGS) -o $@ $(UNIT_OBJECTS) $(UNIT_LIBS) $(UNIT_MOCKS:%=-Wl,--wrap=%)

unit: ddsCheck $(UNIT_TEST)
	$(UNIT_TEST) $(T)

unit-san:
	$(MAKE) UNIT_DIR=obj/san UNIT_CFLAGS="-DCOR_T_ON -g -U_FORTIFY_SOURCE -fsanitize=address,undefined -fno-sanitize-recover=undefined" unit

unit-tsan:
	$(MAKE) UNIT_DIR=obj/tsan UNIT_CFLAGS="-DCOR_T_ON -g -U_FORTIFY_SOURCE -fsanitize=thread" unit

unit-valgrind: ddsCheck $(UNIT_TEST)
	COR_TREE_HEAP=malloc valgrind -q --leak-check=full --errors-for-leak-kinds=definite,indirect --error-exitcode=9 $(UNIT_TEST) $(T)

coverage:
	$(MAKE) UNIT_DIR=obj/cov UNIT_CFLAGS="-DCOR_T_ON -U_FORTIFY_SOURCE --coverage -O0" obj/cov/unitTest
	find obj/cov -name '*.gcda' -delete
	obj/cov/unitTest > obj/cov/unit.log || { cat obj/cov/unit.log; exit 1; }
	@for f in $(SOURCES); do                                                                     \
	   gcov -n -o obj/cov/$${f%.cpp}.o $$f 2> /dev/null | grep -A1 "^File '$$f'" |               \
	   sed -n "s;^Lines executed:\([0-9.]*\)% of \([0-9]*\);\1 \2 $$f;p";                        \
	 done | awk '{ printf "%6.1f %% %5d  %s\n", $$1, $$2, $$3; hit += $$1 * $$2 / 100; all += $$2 }  \
	             END { if (all > 0) printf "%6.1f %% %5d  all\n", 100 * hit / all, all }'

clean:
	rm -f *.o *.d *.so *~ .flags
	rm -rf obj

endif

#
# contract - does this plugin still satisfy BridgeDriver.h?
#
# ⭐ NEEDS NO DDS AT ALL, and that is the point. ddsRegister.cpp includes only
# ddsBridge.hpp, which includes only corBridge's two headers - so the file that
# fills in the BridgeDriver struct, and therefore the file that breaks the
# moment the contract changes, compiles anywhere corBridge is checked out.
#
# That makes it cheap enough to run on every pull request, which is what stops
# this repo rotting. Without it a change to BridgeDriver.h would build clean in
# coraine, skip silently here (no Enabler on a CI runner, so auto turns the
# build OFF) and be discovered by hand, later, by whoever next needed DDS.
#
# The full build still requires the Enabler. This checks the seam, not the
# transport.
#
contract:
	@$(CXX) -std=c++17 -Wall -Werror -fPIC -I$(COR_LIBS) -c ddsRegister.cpp -o /tmp/corDdsBridge-contract.o
	@rm -f /tmp/corDdsBridge-contract.o
	@echo "corDdsBridge: contract OK - BridgeDriver.h is still satisfied"

.PHONY: all install di ci clean ddsCheck contract unit unit-san unit-tsan unit-valgrind coverage

-include $(DEPS) $(UNIT_OBJECTS:.o=.d)
