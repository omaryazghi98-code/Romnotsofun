SHELL := /bin/sh
.DEFAULT_GOAL := help

HOST_CC ?= cc
HOST_AR ?= ar
HOST_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -D_DEFAULT_SOURCE
HOST_ELF := build/romnotsofun-host
UI_HEADER := src/web_ui.h
PS5_HOST ?= ps5
PS5_PORT ?= 9021
RNSF_VERSION ?= 0.4.0-dev
RNSF_BUILD_COMMIT ?= local
RNSF_BUILD_FLAGS := -DRNSF_VERSION='"$(RNSF_VERSION)"' -DRNSF_BUILD_COMMIT='"$(RNSF_BUILD_COMMIT)"'

MBEDTLS_TAG ?= v3.6.4
DEPS_DIR ?= deps
MBEDTLS_DIR := $(DEPS_DIR)/mbedtls
MBEDTLS_LIB := $(MBEDTLS_DIR)/build/lib/libmbedtls.a

SOURCES := src/main.c src/http_server.c src/downloads.c src/library.c src/archive.c src/singleton.c src/startup_log.c src/notify.c
HOST_CPPFLAGS := -Isrc $(RNSF_BUILD_FLAGS)
HOST_LIBS := -pthread -larchive

ifneq ($(wildcard $(MBEDTLS_LIB)),)
SOURCES += src/tls_mbedtls.c
HOST_CPPFLAGS += -DRNSF_HAVE_MBEDTLS -I$(MBEDTLS_DIR)/include
HOST_LIBS += $(MBEDTLS_LIB) $(MBEDTLS_LIB)
endif

.PHONY: all help host ps5 deploy deps deps-clone ui clean clean-deps

all: help

help:
	@printf '%s\n' \
	  'RomNotSoFun targets:' \
	  '  make deps                          Fetch and build mbedTLS (enables HTTPS downloads)' \
	  '  make host                          Build the local PC smoke-test server (auto-prepares deps)' \
	  '  HOST_TLS=0 make host               Build the host server without HTTPS support' \
	  '  make ps5                           Cross-compile the PS5 ELF payload' \
	  '  make deploy PS5_HOST=<console-ip>  Build and send the ELF to the PS5 loader' \
	  '  make ui                            Regenerate the embedded dashboard header' \
	  '  make clean                         Remove generated outputs' \
	  '  make clean-deps                    Remove the cloned mbedTLS dependency'

$(UI_HEADER): ui/index.html tools/embed_ui.py
	python3 tools/embed_ui.py ui/index.html $(UI_HEADER)

ui: $(UI_HEADER)

deps-clone:
	@if [ ! -d $(MBEDTLS_DIR)/.git ]; then \
	  echo 'Cloning mbedTLS $(MBEDTLS_TAG)...'; \
	  git clone --depth 1 --branch $(MBEDTLS_TAG) https://github.com/Mbed-TLS/mbedtls $(MBEDTLS_DIR); \
	fi

deps: $(MBEDTLS_LIB)

$(MBEDTLS_LIB):
	@$(MAKE) deps-clone
	@mkdir -p $(MBEDTLS_DIR)/build/lib $(MBEDTLS_DIR)/build/obj
	@set -e; for src in $(MBEDTLS_DIR)/library/*.c; do \
	  obj=$(MBEDTLS_DIR)/build/obj/$$(basename $$src .c).o; \
	  $(HOST_CC) -O2 -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library -c $$src -o $$obj; \
	done
	$(HOST_AR) -rcs $(MBEDTLS_LIB) $(MBEDTLS_DIR)/build/obj/*.o
	@echo 'mbedTLS ready: $(MBEDTLS_LIB)'

host:
	@if [ "$(HOST_TLS)" = "0" ] || [ "$(HOST_TLS)" = "off" ]; then \
	  echo 'HOST_TLS=0: building without HTTPS support'; \
	elif [ ! -f $(MBEDTLS_LIB) ]; then \
	  $(MAKE) deps || \
	    echo 'warning: could not prepare mbedTLS; building without HTTPS support'; \
	fi
	@$(MAKE) $(HOST_ELF)

$(HOST_ELF): $(SOURCES) src/http_server.h src/downloads.h src/tls.h src/library.h src/rnsf_archive.h src/singleton.h src/startup_log.h src/notify.h src/build_info.h $(UI_HEADER)
	@mkdir -p build
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_CPPFLAGS) $(SOURCES) -o $@ $(HOST_LIBS)
	@if [ ! -f $(MBEDTLS_LIB) ]; then \
	  echo 'note: built without HTTPS support - run "make deps" and rebuild to enable it'; \
	fi

ps5: $(UI_HEADER)
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo 'Set PS5_PAYLOAD_SDK to your ps5-payload-sdk directory.' >&2; exit 1; }
	@$(MAKE) deps-clone
	$(MAKE) -f Makefile.ps5 PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"

deploy:
	@test -n "$(PS5_HOST)" || { echo 'Set PS5_HOST to your PS5 LAN address.' >&2; exit 1; }
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo 'Set PS5_PAYLOAD_SDK to your ps5-payload-sdk directory.' >&2; exit 1; }
	$(MAKE) ps5 PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"
	$(MAKE) -f Makefile.ps5 deploy PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"

clean:
	rm -rf build

clean-deps:
	rm -rf $(DEPS_DIR)
