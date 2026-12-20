# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# FM1Player: an LV2 instrument that plays FM-1 firmware cores (*.fm1core) on Zynthian (Debian trixie, aarch64).
#   make                      fm1player.so
#   make bundle               build/fm1player.lv2/ (the .so, the .ttl files and cores/ with the *.fm1core
#                             from ./cores, which build.sh fills; none is fine), the widget, its help page, LICENSE, NOTICE, SOURCE-OFFER.txt
#   make test                 a host harness: loads the .so and one core from ./cores, plays it, checks audio + screen
# LV2_INC: the directory that holds lv2/ (Debian trixie: apt install lv2-dev)
CC      ?= cc
LV2_INC ?= /usr/include
CFLAGS  ?= -O2
CFLAGS  += -fPIC -fvisibility=hidden -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -I. -I$(LV2_INC)

fm1player.so: fm1player_lv2.c fm1core.h fm1player.map
	$(CC) $(CFLAGS) -shared -Wl,--version-script=fm1player.map -o $@ fm1player_lv2.c -ldl -lm -lpthread

bundle: fm1player.so manifest.ttl gen_ttl.py VERSION
	rm -rf build/fm1player.lv2 && mkdir -p build/fm1player.lv2/cores
	cp fm1player.so manifest.ttl build/fm1player.lv2/
	for f in cores/*.fm1core; do [ ! -e "$$f" ] || cp "$$f" build/fm1player.lv2/cores/; done
	cp widget/zynthian_widget_fm1player.py widget/zynthian_widget_fm1player.html build/fm1player.lv2/
	cp LICENSE NOTICE SOURCE-OFFER.txt build/fm1player.lv2/
	python3 gen_ttl.py build/fm1player.lv2/fm1player.ttl build/fm1player.lv2/cores

test: fm1player.so test/harness.c test/test_knobs.c test/test_knob_ranges.c test/mock_core.c
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/harness test/harness.c -ldl -lm
	cd test && ./harness ../fm1player.so
	$(CC) -shared -fPIC -I. -o test/mock_core.so test/mock_core.c
	$(CC) -O2 -std=gnu99 -w -I$(LV2_INC) -o test/test_knobs test/test_knobs.c -ldl
	cd test && ./test_knobs ../fm1player.so
	$(CC) -O2 -std=gnu99 -w -I$(LV2_INC) -o test/test_knob_ranges test/test_knob_ranges.c -ldl
	cd test && ./test_knob_ranges ../fm1player.so

clean:
	rm -f fm1player.so test/harness test/test_knobs test/test_knob_ranges test/mock_core.so
	rm -rf build

.PHONY: bundle test clean
