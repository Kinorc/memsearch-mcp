# Auto-detect compiler: prefers Rysana FTLC if installed, else g++, else clang++
CXX ?= $(shell command -v ftlc 2>/dev/null || command -v g++ 2>/dev/null || command -v clang++ 2>/dev/null)
ifeq ($(findstring ftlc,$(notdir $(CXX))),ftlc)
  CXXFLAGS ?= -Wall -Werror -O3
else
  CXXFLAGS ?= -std=c++23 -Wall -Wextra -Werror -O3
endif

PYTHON ?= $(shell command -v python3 2>/dev/null || command -v python 2>/dev/null)
TARGET ?= memsearch

.PHONY: all test clean

all: $(TARGET)

$(TARGET): src/memsearch.cpp
	$(CXX) $(CXXFLAGS) $< -o $@

test: $(TARGET)
	$(PYTHON) tests/test_engine.py
	$(PYTHON) tests/test_mcp.py
	$(PYTHON) tests/test_concurrency.py
	$(PYTHON) tests/test_hooks.py

clean:
	rm -f $(TARGET)
