BR_VERSION    := 2025.02.21
BR_TARBALL    := buildroot-$(BR_VERSION).tar.xz
BR_URL        := https://buildroot.org/downloads/$(BR_TARBALL)
BR_DIR        := buildroot-$(BR_VERSION)
DOCKER_IMAGE  := p3-linux-builder:latest
SSH_PUBKEY    ?= $(HOME)/.ssh/id_ed25519.pub
SSH_PRIVKEY   ?= $(HOME)/.ssh/id_ed25519
HOST          ?= p3-tusl2c
PORT          ?= 22
MODULE        ?= drivers/p3_nv11_probe

DOCKER_RUN = docker run --rm \
	-v "$(CURDIR):/work" \
	-w /work \
	-e FORCE_UNSAFE_CONFIGURE=1 \
	-e P3_DEV_HOST_KEY="$(P3_DEV_HOST_KEY)" \
	$(DOCKER_IMAGE)

DOCKER_RUN_IT = docker run --rm -it \
	-v "$(CURDIR):/work" \
	-w /work \
	-e FORCE_UNSAFE_CONFIGURE=1 \
	$(DOCKER_IMAGE)

BR_MAKE = make -C /work/$(BR_DIR) \
	O=/work/output \
	BR2_EXTERNAL=/work \
	BR2_DL_DIR=/work/dl

.PHONY: help docker-build fetch-buildroot sync-ssh-key defconfig build kernel sdk stack \
        menuconfig linux-menuconfig save-defconfig save-linux-config \
        build-module check-sse2 qemu qemu-iso test ssh deploy-kernel deploy-kexec \
        deploy-mod netconsole-listen flash-ssd clean distclean

help:
	@echo "p3-linux (Buildroot OS for Pentium III Tualatin 1.4GHz / ASUS TUSL2-C)"
	@echo ""
	@echo "Build targets:"
	@echo "  make build              Full build -> output/images/p3-linux.img + p3-linux.iso"
	@echo "  make stack              Cross-compile nv11drm.ko, libcelsius (P3) & p3mark-p3"
	@echo "  make kernel             Fast incremental Linux kernel rebuild (+ re-pack images)"
	@echo "  make sdk                Export standalone cross-compile toolchain tarball"
	@echo "  make build-module       Cross-compile out-of-tree module (MODULE=$(MODULE))"
	@echo "  make check-sse2         Static objdump scan for SSE2 instructions in target"
	@echo ""
	@echo "Test targets (QEMU -cpu pentium3 -m 512):"
	@echo "  make test               Full automated suite: SSE2 audit, SSD img, kexec, ISO, module"
	@echo "  make qemu               Boot p3-linux.img interactively in QEMU (SSH: localhost:2222)"
	@echo "  make qemu-iso           Boot p3-linux.iso (live CD) interactively in QEMU"
	@echo ""
	@echo "Deploy & hardware targets:"
	@echo "  make flash-ssd DEV=/dev/sdX           Safely flash & verify p3-linux.img to SSD"
	@echo "  make ssh HOST=<ip>                    SSH into the P3"
	@echo "  make deploy-kexec HOST=<ip>           Upload bzImage.test, kexec, promote ONLY if SSH returns"
	@echo "  make deploy-kernel HOST=<ip>          Install bzImage + modules directly to /boot"
	@echo "  make deploy-mod HOST=<ip> MODULE=...  Build, install, depmod & modprobe out-of-tree module"
	@echo "  make netconsole-listen                Listen on UDP :6666 for live kernel dmesg/oops"
	@echo ""
	@echo "Config targets:"
	@echo "  make menuconfig / make linux-menuconfig"
	@echo "  make save-defconfig / make save-linux-config"

docker-build:
	docker build -t $(DOCKER_IMAGE) docker/

fetch-buildroot:
	@if [ ! -d "$(BR_DIR)" ]; then \
		mkdir -p dl; \
		if [ ! -f "dl/$(BR_TARBALL)" ]; then \
			curl -fL "$(BR_URL)" -o "dl/$(BR_TARBALL)"; \
		fi; \
		tar -xf "dl/$(BR_TARBALL)"; \
	fi

sync-ssh-key:
	@if [ -f "$(SSH_PUBKEY)" ]; then \
		cp -f "$(SSH_PUBKEY)" .ssh_authorized_keys; \
		echo "==> Baking SSH public key from $(SSH_PUBKEY)"; \
	else \
		rm -f .ssh_authorized_keys; \
		echo "==> Note: $(SSH_PUBKEY) not found; cleared stale .ssh_authorized_keys (root SSH requires key auth)."; \
	fi

defconfig: fetch-buildroot
	$(DOCKER_RUN) $(BR_MAKE) tusl2c_defconfig

build: fetch-buildroot sync-ssh-key
	$(DOCKER_RUN) bash -euo pipefail -c ' \
		if [ ! -f /work/output/.config ] || [ /work/configs/tusl2c_defconfig -nt /work/output/.config ]; then \
			$(BR_MAKE) tusl2c_defconfig; \
		fi; \
		$(BR_MAKE)'

kernel: fetch-buildroot
	$(DOCKER_RUN) bash -euo pipefail -c '$(BR_MAKE) linux-rebuild && $(BR_MAKE)'

sdk: fetch-buildroot
	$(DOCKER_RUN) $(BR_MAKE) sdk

menuconfig: fetch-buildroot
	$(DOCKER_RUN_IT) $(BR_MAKE) menuconfig

linux-menuconfig: fetch-buildroot
	$(DOCKER_RUN_IT) $(BR_MAKE) linux-menuconfig

save-defconfig: fetch-buildroot
	$(DOCKER_RUN) $(BR_MAKE) savedefconfig BR2_DEFCONFIG=/work/configs/tusl2c_defconfig

save-linux-config: fetch-buildroot
	$(DOCKER_RUN) $(BR_MAKE) linux-update-defconfig

build-module:
	$(DOCKER_RUN) /work/scripts/build-module.sh "$(MODULE)"

stack:
	$(DOCKER_RUN) /work/scripts/build-module.sh "drivers/nv11drm"
	$(MAKE) -C celsius CROSS=1 all
	$(MAKE) -C demos/p3mark CROSS=1 all

check-sse2:
	$(DOCKER_RUN) /work/scripts/check-no-sse2.sh

qemu:
	docker run --rm -it \
		-v "$(CURDIR):/work" \
		-p 127.0.0.1:2222:2222 \
		-w /work \
		$(DOCKER_IMAGE) \
		/work/scripts/qemu-run.sh img

qemu-iso:
	docker run --rm -it \
		-v "$(CURDIR):/work" \
		-p 127.0.0.1:2222:2222 \
		-w /work \
		$(DOCKER_IMAGE) \
		/work/scripts/qemu-run.sh iso

test: build-module
	docker run --rm \
		-v "$(CURDIR):/work" \
		-v "$(SSH_PRIVKEY):/root/.test_id_ed25519:ro" \
		-w /work \
		$(DOCKER_IMAGE) \
		/work/scripts/qemu-test.sh

ssh:
	ssh -p $(PORT) -o StrictHostKeyChecking=accept-new root@$(HOST)

deploy-kernel:
	./scripts/deploy-kernel.sh "$(HOST)" "$(PORT)" --install

deploy-kexec:
	./scripts/deploy-kernel.sh "$(HOST)" "$(PORT)" --kexec

deploy-mod: build-module
	@set -euo pipefail; \
	KO=$$(ls -1 "$(MODULE)"/*.ko | head -n 1); \
	MODNAME=$$(basename "$$KO" .ko); \
	echo "==> Deploying $$KO to root@$(HOST)..."; \
	KVER=$$(ssh -p $(PORT) -o StrictHostKeyChecking=accept-new -o BatchMode=yes "root@$(HOST)" 'uname -r'); \
	ssh -p $(PORT) -o StrictHostKeyChecking=accept-new -o BatchMode=yes "root@$(HOST)" "mkdir -p /lib/modules/$${KVER}/extra"; \
	scp -P $(PORT) -O -o StrictHostKeyChecking=accept-new -o BatchMode=yes "$$KO" "root@$(HOST):/lib/modules/$${KVER}/extra/"; \
	ssh -p $(PORT) -o StrictHostKeyChecking=accept-new -o BatchMode=yes "root@$(HOST)" \
		"set -eu; depmod -a; (modprobe -r $$MODNAME 2>/dev/null || true); rc=0; modprobe $$MODNAME || rc=\$$?; dmesg | tail -n 20; exit \$$rc"

netconsole-listen:
	@echo "==> Listening for p3-linux netconsole UDP logs on port 6666 (Ctrl-C to stop)..."
	@echo "    On the P3, run: p3-netconsole <this-host-ip> 6666"
	@python3 -u -c 'import socket; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.bind(("0.0.0.0",6666)); print("Ready."); exec("while True:\n data,_=s.recvfrom(4096)\n print(data.decode(\"utf-8\",\"replace\"),end=\"\",flush=True)")'

flash-ssd:
	./scripts/flash-ssd.sh "$(DEV)" $(FLASH_ARGS)

clean:
	rm -rf output

distclean:
	rm -rf output dl $(BR_DIR) .ssh_authorized_keys .ssh_host_*
