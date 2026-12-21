NUGGET_DIR  ?= ../nugget-linux
SAMPLE_EPUB ?= ../testbooks/project_hail_mary.epub
SRC_VOL     := $(shell [ -d "$(NUGGET_DIR)/src/linux" ] && echo "$(abspath $(NUGGET_DIR))/src" || echo macplus-src)
PY          := $(if $(wildcard $(NUGGET_DIR)/.venv/bin/python3),$(abspath $(NUGGET_DIR))/.venv/bin/python3,python3)
HDA_OUT     := $(abspath $(NUGGET_DIR))/floppy/HD00_nugget_linux_radius.hda

CORE_SRCS := src/bookio.c src/inflate.c src/zipread.c src/epub.c src/layout.c src/epubtrim.c
APP_SRCS  := src/nugbook.c $(CORE_SRCS)
APP_HDRS  := src/bookio.h src/inflate.h src/zipread.h src/epub.h src/layout.h src/epubtrim.h \
             $(NUGGET_DIR)/userland/nugapp/nugapp.c $(NUGGET_DIR)/userland/nugapp/nugapp.h $(NUGGET_DIR)/userland/nugapp/nugproto.h

.PHONY: all radius app 68000 68020 both hda test trim clean

# Default: build 68020 Radius binary and install into HD00_nugget_linux_radius.hda
all: hda

radius: NugBook
app: NugBook

NugBook: $(APP_SRCS) $(APP_HDRS)
	docker run --rm -v macplus-xtools:/home/build/x-tools -v macplus-work:/home/build/work \
	  -v "$(abspath $(NUGGET_DIR))/userland":/userland:ro \
	  -v "$(SRC_VOL)":/src:ro \
	  -v "$(abspath $(NUGGET_DIR))/desktop":/desktop:ro \
	  -v "$(CURDIR)":/app -w /app \
	  -e STACK=8192 -e RADIUS=1 -e CFLAGS="-I/tmp/inc -I/app/src" -e KEEP_SYMS=1 \
	  macplus-build bash -c '\
	    set -e; \
	    mkdir -p /tmp/inc && /userland/nugdesk-fonts.sh /tmp/inc; \
	    /userland/nugapp/build-app.sh /app/NugBook $(addprefix /app/,$(APP_SRCS))'
	ls -l NugBook

# Install NugBook into both /usr/bin/nugbook (romfs) and Applications/NugBook (HFS) in the Radius HDA
hda: NugBook
	cp NugBook "$(abspath $(NUGGET_DIR))/floppy/build/apps/Applications/NugBook"
	docker run --rm -v macplus-work:/home/build/work \
	  -v "$(abspath $(NUGGET_DIR))/floppy":/floppy \
	  -v "$(CURDIR)":/app:ro \
	  macplus-build bash -c '\
	    set -e; \
	    D=/home/build/work/rootfs-desktop-radius; \
	    mkdir -p "$$D/usr/bin"; \
	    cp /app/NugBook "$$D/usr/bin/nugbook"; \
	    chmod 0755 "$$D/usr/bin/nugbook"; \
	    genromfs -f /floppy/build/romfs.bin -d "$$D" -V macplus; \
	    ls -l "$$D/usr/bin/nugbook" /floppy/build/romfs.bin'
	cd "$(abspath $(NUGGET_DIR))/floppy" && \
	  WP=""; [ -d build/wallpapers ] && WP="--wallpapers build/wallpapers"; \
	  "$(PY)" -I mkfloppy.py --header bootblock-header.bin --boot boot.bin --stage2 build/stage2.bin \
	    --stream hd,DESKTOP,build/stream-hd.bin --root build/romfs.bin \
	    --size $$((5 * 1024 * 1024)) --volname "Nugget HD" --apps build/apps $$WP \
	    --out nugget-68k-radius-hd.dsk && \
	  python3 -I mkhda.py nugget-68k-radius-hd.dsk build/scsidrvr.bin HD00_nugget_linux_radius.hda
	ls -lh "$(HDA_OUT)"

# Stock 68000 build (runs on Mac Plus/SE/Classic, Lisa, and Radius)
68000: NugBook-68000

NugBook-68000: $(APP_SRCS) $(APP_HDRS)
	docker run --rm -v macplus-xtools:/home/build/x-tools -v macplus-work:/home/build/work \
	  -v "$(abspath $(NUGGET_DIR))/userland":/userland:ro \
	  -v "$(SRC_VOL)":/src:ro \
	  -v "$(abspath $(NUGGET_DIR))/desktop":/desktop:ro \
	  -v "$(CURDIR)":/app -w /app \
	  -e STACK=8192 -e CFLAGS="-I/tmp/inc -I/app/src" -e KEEP_SYMS=1 \
	  macplus-build bash -c '\
	    set -e; \
	    mkdir -p /tmp/inc && /userland/nugdesk-fonts.sh /tmp/inc; \
	    /userland/nugapp/build-app.sh /app/NugBook-68000 $(addprefix /app/,$(APP_SRCS))'
	ls -l NugBook-68000

68020: NugBook
	cp -f NugBook NugBook-68020

both: 68000 68020

trim:
	python3 epubtrim.py "$(SAMPLE_EPUB)" project_hail_mary_trimmed.epub --stats

test:
	python3 epubtrim.py "$(SAMPLE_EPUB)" /tmp/nugbook_test_deflate.epub
	python3 epubtrim.py "$(SAMPLE_EPUB)" /tmp/nugbook_test_store.epub --store
	cc -Wall -Wextra -g -fsanitize=address,undefined -Isrc $(CORE_SRCS) tests/test_core.c -o /tmp/nugbook_test_core
	/tmp/nugbook_test_core /tmp/nugbook_test_deflate.epub /tmp/nugbook_test_store.epub
	rm -f /tmp/nugbook_test_core /tmp/nugbook_test_deflate.epub /tmp/nugbook_test_store.epub

clean:
	rm -f NugBook NugBook.gdb
