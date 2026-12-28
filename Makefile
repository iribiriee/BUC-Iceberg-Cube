# make             compiles everything; buc uses one thread per processor core
# make nothreads   the same, but buc uses one thread
# make clean       deletes the compiled programs
#
# Both ways create the same file, buc, so the last one you ran is what you have.
# buc is compiled again every time, because make cannot see which kind it was.

CXX = g++
CXXFLAGS = -std=c++17 -O2 -Wall -pthread
TOOLS = gen brute printview

.PHONY: threads nothreads clean

threads: $(TOOLS) ; $(CXX) $(CXXFLAGS) -o buc buc.cpp

nothreads: $(TOOLS) ; $(CXX) $(CXXFLAGS) -DDEFAULT_THREADS=1 -o buc buc.cpp

clean: ; rm -f buc $(TOOLS)
