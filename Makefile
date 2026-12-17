NUGGET_DIR  ?= ../nugget-linux
SAMPLE_EPUB ?= ../testbooks/project_hail_mary.epub
SRC_VOL     := $(shell [ -d "$(NUGGET_DIR)/src/linux" ] && echo "$(abspath $(NUGGET_DIR))/src" || echo macplus-src)

CORE_SRCS := src/bookio.c src/inflate.c src/zipread.c src/epub.c src/layout.c src/epubtrim.c
APP_SRCS  := src/nugbook.c $(CORE_SRCS)

.PHONY: all app radius test trim clean

all: app

app: NugBook

NugBook: $(APP_SRCS) src/bookio.h src/inflate.h src/zipread.h src/epub.h src/layout.h src/epubtrim.h
	docker run --rm -v macplus-xtools:/home/build/x-tools -v macplus-work:/home/build/work \
	  -v "$(abspath $(NUGGET_DIR))/userland":/userland:ro \
	  -v "$(SRC_VOL)":/src:ro \
	  -v "$(abspath $(NUGGET_DIR))/desktop":/desktop:ro \
	  -v "$(CURDIR)":/app -w /app \
	  -e STACK=8192 -e CFLAGS="-I/tmp/inc -I/app/src" -e KEEP_SYMS=1 \
	  macplus-build bash -c '\
	    set -e; \
	    mkdir -p /tmp/inc && /userland/nugdesk-fonts.sh /tmp/inc; \
	    /userland/nugapp/build-app.sh /app/NugBook $(addprefix /app/,$(APP_SRCS))'
	ls -l NugBook

# 68020-optimized build for Mac SE + Radius accelerator (runs on 68020+ only)
radius: $(APP_SRCS) src/bookio.h src/inflate.h src/zipread.h src/epub.h src/layout.h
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
