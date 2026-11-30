# Makefile for the mts_esp Pure Data external library.
#
# Usage:
#   make                    build mts_esp.pd_linux / .pd_darwin / .dll
#   make PDINC=/path/to/pd/src   override the m_pd.h include directory
#   make install PDLIBDIR=~/.local/lib/pd/extra   install
#   make clean

NAME := mts_esp
EXTENSION := $(shell uname -s 2>/dev/null || echo MINGW)

UNAME := $(shell uname -s)
ifeq ($(UNAME),Linux)
  EXTENSION := pd_linux
  PDINC ?= /usr/include/pd
  CFLAGS += -fPIC
  LDFLAGS += -shared -fPIC
  LDLIBS += -lm -ldl
  CC := cc
  CXX := c++
endif
ifeq ($(UNAME),Darwin)
  EXTENSION := pd_darwin
  PDINC ?= /Applications/Pd.app/Contents/Resources/src
  CFLAGS += -fPIC
  LDFLAGS += -shared -fPIC -undefined dynamic_lookup
  LDLIBS += -lm
  CC := cc
  CXX := c++
endif
ifneq (,$(findstring MINGW,$(UNAME)))
  EXTENSION := dll
  PDINC ?= /c/Pd/src
  LDFLAGS += -shared -static-libgcc -static-libstdc++
  LDLIBS += -lm
  CC := gcc
  CXX := g++
endif

CFLAGS += -DPD -I$(PDINC) -Isource -O2 -Wall -Wextra -std=c11
CXXFLAGS += -DPD -I$(PDINC) -Isource -O2 -fPIC -Wall -Wextra -std=c++11

SRCS_C := source/mts_esp.c
SRCS_CXX := source/libMTSClient.cpp
OBJS := $(SRCS_C:.c=.o) $(SRCS_CXX:.cpp=.o)

all: $(NAME).$(EXTENSION)

$(NAME).$(EXTENSION): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

source/%.o: source/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

source/%.o: source/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

install: all
	install -d $(DESTDIR)$(PDLIBDIR)/$(NAME)
	install -m 644 $(NAME).$(EXTENSION) $(NAME)-meta.pd \
		mts-mtof-help.pd mts-mtof~-help.pd mts-ftom-help.pd README.md \
		$(DESTDIR)$(PDLIBDIR)/$(NAME)/

clean:
	rm -f $(NAME).$(EXTENSION) source/*.o

.PHONY: all install clean test

test: all
	$(CC) $(CFLAGS) -c -o tests/stub_test.o tests/stub_test.c
	$(CXX) -o tests/stub_test tests/stub_test.o source/mts_esp.o source/libMTSClient.o $(LDLIBS)
	./tests/stub_test

clean: clean-test

clean-test:
	rm -f tests/stub_test tests/stub_test.o
