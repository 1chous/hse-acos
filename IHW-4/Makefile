CC = cc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Werror -O2
COMMON = src/net.c src/config.c

.PHONY: all check report
all: build/elevator-server build/elevator-client build/elevator-observer

build:
	mkdir -p build

build/elevator-server: src/server.c src/model.c $(COMMON) src/common.h | build
	$(CC) $(CFLAGS) src/server.c src/model.c $(COMMON) -o $@

build/elevator-client: src/client.c $(COMMON) src/common.h | build
	$(CC) $(CFLAGS) src/client.c $(COMMON) -o $@

build/elevator-observer: src/observer.c $(COMMON) src/common.h | build
	$(CC) $(CFLAGS) src/observer.c $(COMMON) -o $@

check: all
	python3 tests/test.py

report:
	mkdir -p build/report
	if command -v tectonic >/dev/null 2>&1; then \
		tectonic --keep-logs --outdir build/report report/ACOS_IHW-4.tex; \
	else \
		cd report && pdflatex -interaction=nonstopmode -halt-on-error -output-directory=../build/report ACOS_IHW-4.tex && \
		pdflatex -interaction=nonstopmode -halt-on-error -output-directory=../build/report ACOS_IHW-4.tex; \
	fi
	cp build/report/ACOS_IHW-4.pdf report/ACOS_IHW-4.pdf
