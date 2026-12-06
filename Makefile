SHELL := /bin/sh
.DEFAULT_GOAL := help

HOST_CC ?= cc
HOST_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror
HOST_ELF := build/romnotsofun-host
UI_HEADER := src/web_ui.h
PS5_HOST ?= ps5
PS5_PORT ?= 9021

.PHONY: all help host ps5 deploy clean ui

all: help

help:
	@printf '%s\n' \
	  'RomNotSoFun targets:' \
	  '  make host                         Build the local PC smoke-test server' \
	  '  make ps5                          Cross-compile the PS5 ELF payload' \
	  '  make deploy PS5_HOST=<console-ip> Build and send the ELF to the PS5 loader' \
	  '  make ui                           Regenerate the embedded dashboard header' \
	  '  make clean                        Remove generated outputs'

$(UI_HEADER): ui/index.html tools/embed_ui.py
	python3 tools/embed_ui.py ui/index.html $(UI_HEADER)

ui: $(UI_HEADER)

host: $(HOST_ELF)

$(HOST_ELF): src/main.c src/http_server.c src/http_server.h $(UI_HEADER)
	@mkdir -p build
	$(HOST_CC) $(HOST_CFLAGS) -Isrc src/main.c src/http_server.c -o $@

ps5: $(UI_HEADER)
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo 'Set PS5_PAYLOAD_SDK to your ps5-payload-sdk directory.' >&2; exit 1; }
	$(MAKE) -f Makefile.ps5 PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"

deploy:
	@test -n "$(PS5_HOST)" || { echo 'Set PS5_HOST to your PS5 LAN address.' >&2; exit 1; }
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo 'Set PS5_PAYLOAD_SDK to your ps5-payload-sdk directory.' >&2; exit 1; }
	$(MAKE) ps5 PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"
	$(MAKE) -f Makefile.ps5 deploy PS5_PAYLOAD_SDK="$(PS5_PAYLOAD_SDK)" PS5_HOST="$(PS5_HOST)" PS5_PORT="$(PS5_PORT)"

clean:
	rm -rf build
