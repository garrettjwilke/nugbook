MAC68K_DIR  ?= $(abspath ../../..)
SAMPLE_EPUB ?= $(abspath $(MAC68K_DIR)/../testbooks/project_hail_mary.epub)
DOCKER_IMG  ?= macplus-build

APP_NAME    := NugBook
APP_CAT     := Applications
CORE_SRCS   := src/bookio.c src/inflate.c src/zipread.c src/epub.c src/layout.c src/epubtrim.c
APP_SRCS    := src/nugbook.c $(CORE_SRCS)
APP_HDRS    := src/bookio.h src/inflate.h src/zipread.h src/epub.h src/layout.h src/epubtrim.h \
               $(MAC68K_DIR)/src/sdk/include/nugapp.h $(MAC68K_DIR)/src/sdk/include/nugproto.h

OUT_68000   := $(MAC68K_DIR)/build/apps/68000/$(APP_CAT)/$(APP_NAME)
OUT_68020   := $(MAC68K_DIR)/build/apps/68020/$(APP_CAT)/$(APP_NAME)

DOCKER_RUN  := docker run --rm \
  -v macplus-xtools:/home/build/x-tools \
  -v macplus-work:/home/build/work \
  -v "$(abspath $(MAC68K_DIR))":/repo \
  -e REPO=/repo \
  $(DOCKER_IMG)

.PHONY: all 68000 68020 both radius app test trim clean

all: both
radius: 68020
app: 68020

68000: $(OUT_68000)
$(OUT_68000): $(APP_SRCS) $(APP_HDRS)
	$(DOCKER_RUN) env ARCH=68000 STACK=8192 CFLAGS="-I/repo/src/apps/nugbook/src" \
	  /repo/scripts/build-app.sh /repo/build/apps/68000/$(APP_CAT)/$(APP_NAME) \
	  $(addprefix /repo/src/apps/nugbook/,$(APP_SRCS))

68020: $(OUT_68020)
$(OUT_68020): $(APP_SRCS) $(APP_HDRS)
	$(DOCKER_RUN) env ARCH=68020 STACK=8192 CFLAGS="-I/repo/src/apps/nugbook/src" \
	  /repo/scripts/build-app.sh /repo/build/apps/68020/$(APP_CAT)/$(APP_NAME) \
	  $(addprefix /repo/src/apps/nugbook/,$(APP_SRCS))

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
	rm -f $(OUT_68000) $(OUT_68020) NugBook NugBook-68000 NugBook-68020 NugBook.gdb
