# Convenience targets for the emulator subproject.
.PHONY: all m1 m2 build-qemu rom-stub inspect clean

all: m1

m1:
	./scripts/run_m1.sh

m2:
	./scripts/run_m2.sh

build-qemu:
	./scripts/build_qemu_m1.sh

rom-stub:
	$(MAKE) -C firmware

inspect:
	python3 tools/inspect_dump.py ../smartlink_flash/dump.bin

clean:
	$(MAKE) -C firmware clean
	rm -rf qemu/work
	find . -name __pycache__ -type d -prune -exec rm -rf {} +
