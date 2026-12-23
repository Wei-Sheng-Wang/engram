CXX ?= c++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CXXFLAGS += -pthread

UNAME_S := $(shell uname -s)

ifeq ($(UNAME_S),Linux)
  ifeq ($(shell pkg-config --exists liburing && echo yes),yes)
    CPPFLAGS += -DHAVE_LIBURING $(shell pkg-config --cflags liburing)
    LDLIBS += $(shell pkg-config --libs liburing)
  else
    $(warning liburing not found (apt install liburing-dev); building without the refill reader)
  endif
endif

BUILD := ../build
ENGRAM := $(BUILD)/engram_rows_bench

all: $(ENGRAM)

$(ENGRAM): engram_rows_bench.cpp
	@mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $< $(LDLIBS)

# Third-party Mooncake sources are built without -Wpedantic -Wextra so their
# warnings cannot hide warnings from our own files.
MC_COMMIT := f5990e4fa1b4947eff49cd7c2aa3ec423465be71
MC_CXXFLAGS := $(filter-out -Wpedantic -Wextra,$(CXXFLAGS))

mooncake:
	@if [ "$(UNAME_S)" != "Linux" ]; then \
	  echo "error: mooncake target needs Linux (liburing, libglog); got $(UNAME_S)" >&2; \
	  exit 1; \
	fi
	bash fetch_mooncake.sh
	@set -e; \
	MC=../build/mooncake; OBJ=$$MC/obj; mkdir -p $$OBJ; \
	for D in 32 64 128 255; do \
	  dir=$$MC/d$$D; depth=$$D; \
	  if [ ! -d "$$dir" ]; then echo "error: missing $$MC/d$$D" >&2; exit 1; fi; \
	  patched=1; [ "$$depth" = 32 ] && patched=0; \
	  $(CXX) $(MC_CXXFLAGS) -DUSE_URING -I$$MC/shim -I$$MC/include -I$$MC/src -I$$dir \
	    -c $$dir/uring_file.cpp -o $$OBJ/uring_$$depth.o; \
	  $(CXX) $(MC_CXXFLAGS) -DUSE_URING -I$$MC/shim -I$$MC/include -I$$MC/src \
	    -c $$MC/src/posix_file.cpp -o $$OBJ/posix_$$depth.o; \
	  $(CXX) $(CXXFLAGS) -DUSE_URING -DHAVE_MOONCAKE -DMOONCAKE_DEPTH=$$depth -DMOONCAKE_PATCHED=$$patched \
	    -DMOONCAKE_COMMIT=\"$(MC_COMMIT)\" -I$$MC/shim -I$$MC/include \
	    -c engram_rows_bench.cpp -o $$OBJ/engram_mc$$depth.o; \
	  $(CXX) $(CXXFLAGS) -o ../build/engram_rows_bench_mc$$depth \
	    $$OBJ/engram_mc$$depth.o $$OBJ/uring_$$depth.o $$OBJ/posix_$$depth.o \
	    -luring -lglog; \
	done

clean:
	rm -f $(ENGRAM)
	rm -f $(BUILD)/engram_rows_bench_mc*
	rm -rf $(BUILD)/mooncake/obj

.PHONY: all mooncake clean
