# make               compiles everything needed for the two base programs
# make clean         deletes the compiled programs
#
# Each program has the name of its file: buc_in_memory.cpp gives buc_in_memory.
# make compiles again only the programs whose .cpp file changed.
#
# make multithread   compiles buc_multithread too. For later: test.sh and
#                    timing.sh do not use it.

CXX = g++
CXXFLAGS = -std=c++17 -O2 -Wall
PROGRAMS = buc_in_memory buc_out_memory gen brute printview

.PHONY: all multithread clean

all: $(PROGRAMS)

multithread: CXXFLAGS += -pthread
multithread: buc_multithread

clean: ; rm -f $(PROGRAMS) buc_multithread
