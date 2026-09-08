LLVM_MOS_CLANG := $(HOME)/.local/share/llvm-mos-sdk/bin/clang
PRG := build/fps-monitor.prg

.PHONY: build test clean

build: $(PRG)

$(PRG): src/main.c src/link.ld
	mkdir -p build
	$(LLVM_MOS_CLANG) --target=mos-c64 -Os -Wl,-L,src -o $(PRG) src/main.c

test:
	python3 -m unittest tests/test_regressions.py -v

clean:
	rm -rf build
