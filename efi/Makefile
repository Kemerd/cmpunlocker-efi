ARCH := x86_64
CC := gcc
LD := ld
OBJCOPY := objcopy
EFI_INCLUDE ?= /usr/include/efi
EFI_LIBDIR ?= /usr/lib64
BUILD := build/preboot
PYTHON ?= python3
BOOTER_SOURCE ?= firmware/nvidia/g_bindata_kgspGetBinArchiveBooterLoadUcode_GA100.c
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -fpic -ffreestanding \
          -fno-stack-protector -fno-stack-check -fshort-wchar -mno-red-zone \
          -maccumulate-outgoing-args -DGNU_EFI_USE_MS_ABI \
          -I$(EFI_INCLUDE) -I$(EFI_INCLUDE)/$(ARCH)
LDFLAGS := -nostdlib -znocombreloc -T $(EFI_LIBDIR)/elf_$(ARCH)_efi.lds \
           -shared -Bsymbolic -L$(EFI_LIBDIR)
HOST_CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -I. -I$(BUILD)
OBJECTS := main config fuses recovery pcie booter dma initialize iff boot_config handoff ui
TESTS := config fuses recovery pcie pci_identity booter initialize iff boot_config efi_main handoff capabilities ui

.PHONY: all test clean
all: $(BUILD)/cmp-preboot.efi

test: $(addprefix $(BUILD)/,$(addsuffix _test,$(TESTS)))
	@set -e; for test in $(TESTS); do echo "RUN $$test"; $(BUILD)/$${test}_test; done
	$(PYTHON) -m unittest discover -s tests -p 'extract_booter_test.py'
	$(PYTHON) -m unittest discover -s ../tests -p 'test_*.py'

$(BUILD):
	mkdir -p $@

$(BUILD)/booter_image.h: tools/extract_booter.py $(BOOTER_SOURCE) | $(BUILD)
	$(PYTHON) $< $(BOOTER_SOURCE) $@

$(BUILD)/%.o: %.c $(wildcard *.h) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) -c $< -o $@

$(BUILD)/booter.o: $(BUILD)/booter_image.h

$(BUILD)/cmp-preboot.so: $(addprefix $(BUILD)/,$(addsuffix .o,$(OBJECTS)))
	$(LD) $(LDFLAGS) $(EFI_LIBDIR)/crt0-efi-$(ARCH).o $^ -lefi -lgnuefi -o $@

$(BUILD)/cmp-preboot.efi: $(BUILD)/cmp-preboot.so
	$(OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic -j .dynsym \
		-j .rel -j .rela -j .reloc --output-target=efi-app-$(ARCH) $< $@

$(BUILD)/config_test: tests/config_test.c config.c config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/config_test.c config.c -o $@

$(BUILD)/fuses_test: tests/fuses_test.c fuses.c fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/fuses_test.c fuses.c -o $@

$(BUILD)/capabilities_test: tests/capabilities_test.c fuses.c fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/capabilities_test.c fuses.c -o $@

$(BUILD)/recovery_test: tests/recovery_test.c recovery.c recovery.h fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/recovery_test.c recovery.c -o $@

$(BUILD)/pcie_test: tests/pcie_test.c pcie.c pcie.h recovery.h fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/pcie_test.c pcie.c -o $@

$(BUILD)/pci_identity_test: tests/pci_identity_test.c pcie.c pcie.h recovery.h fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/pci_identity_test.c pcie.c -o $@

$(BUILD)/booter_test: tests/booter_test.c booter.c booter.h gpu_io.h fuses.h config.h $(BUILD)/booter_image.h Makefile
	$(CC) $(HOST_CFLAGS) tests/booter_test.c booter.c -o $@

$(BUILD)/initialize_test: tests/initialize_test.c initialize.c initialize.h gpu_io.h fuses.c fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/initialize_test.c initialize.c fuses.c -o $@

$(BUILD)/iff_test: tests/iff_test.c iff.c iff.h gpu_io.h fuses.h config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/iff_test.c iff.c -o $@

$(BUILD)/boot_config_test: tests/boot_config_test.c boot_config.c boot_config.h Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) tests/boot_config_test.c boot_config.c -o $@

$(BUILD)/efi_main_test: tests/efi_main_test.c main.c config.c boot_config.c $(wildcard *.h tests/efi_main_stubs/*.h) Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) -Itests/efi_main_stubs tests/efi_main_test.c config.c boot_config.c -o $@

$(BUILD)/handoff_test: tests/handoff_test.c handoff.c handoff.h boot_config.c boot_config.h $(wildcard tests/efi_main_stubs/*.h) Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) -Itests/efi_main_stubs tests/handoff_test.c boot_config.c -o $@

$(BUILD)/ui_test: tests/ui_test.c ui.c $(wildcard *.h tests/efi_main_stubs/*.h) Makefile | $(BUILD)
	$(CC) $(HOST_CFLAGS) -Itests/efi_main_stubs tests/ui_test.c -o $@

clean:
	rm -f $(addprefix $(BUILD)/,$(addsuffix .o,$(OBJECTS))) \
		$(addprefix $(BUILD)/,$(addsuffix _test,$(TESTS))) \
		$(BUILD)/booter_image.h $(BUILD)/cmp-preboot.so $(BUILD)/cmp-preboot.efi
