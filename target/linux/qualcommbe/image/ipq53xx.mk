define Build/fit-inline-rootfs
	rm -f $@.dtb $@.kernel
	cp $@ $@.kernel
	cp $(word 2,$(1)) $@.dtb
	cp $@.kernel $@
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	rootfs_offset="$$(grep -oba hsqs $@ | head -n1 | cut -d: -f1)"; \
	[ -n "$$rootfs_offset" ] || { echo "Failed to locate SquashFS in $@"; exit 1; }; \
	pad="$$(( (4096 - ($$rootfs_offset % 4096)) % 4096 ))"; \
	cp $(word 2,$(1)) $@.dtb; \
	dd if=/dev/zero bs=1 count="$$pad" >> $@.dtb 2>/dev/null; \
	cp $@.kernel $@; \
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	rm -f $@.dtb $@.kernel
endef

# QSDK-format FIT factory image for GL NAND devices: 'script' node with the
# same flash commands as the stock .bin plus the whole UBI as an 'ubi' image.
# This is the format stock GL firmware's local upgrade and GL's U-Boot web
# recovery / 'lf' TFTP command expect.
define Build/gl-nand-factory
	$(TOPDIR)/scripts/mkits-qsdk-ipq-image.sh $@.its \
		$(TOPDIR)/target/linux/qualcommbe/image/gl-be3600-factory.bootscript \
		ubi $@
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) mkimage -f $@.its $@.new
	mv $@.new $@
	rm -f $@.its
endef

# Second kernel FIT for the GL-BE3600's firmware slot B: the same kernel with
# the slot-B DTB (root on UBI volume id 4), added to the sysupgrade tar as
# "kernel-b". $@ is the tar; "kernel" in it stays the slot-A FIT, which is
# also what a pre-slot sysupgrade and factory.bin install.
define Build/gl-be3600-kernel-b
	mkdir -p $@.kb/x
	cp $(KDIR)/$(KERNEL_NAME) $@.kb/k
	$(STAGING_DIR_HOST)/bin/lzma e $@.kb/k -lc1 -lp2 -pb2 $@.kb/k.lzma
	$(TOPDIR)/scripts/mkits.sh \
		-D $(DEVICE_NAME) -o $@.kb/k.its -k $@.kb/k.lzma -C lzma \
		-d $(KDIR)/image-$(word 2,$(DEVICE_DTS)).dtb \
		-a $(KERNEL_LOADADDR) -e $(if $(KERNEL_ENTRY),$(KERNEL_ENTRY),$(KERNEL_LOADADDR)) \
		-c $(DEVICE_DTS_CONFIG) -A $(LINUX_KARCH) -v $(LINUX_VERSION)
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) mkimage -f $@.kb/k.its $@.kb/kernel-b
	tar -C $@.kb/x -xf $@
	cp $@.kb/kernel-b $@.kb/x/sysupgrade-$(if $(BOARD_NAME),$(BOARD_NAME),$(DEVICE_NAME))/kernel-b
	tar -C $@.kb/x --sort=name --owner=0 --group=0 --numeric-owner \
		$(if $(SOURCE_DATE_EPOCH),--mtime=@$(SOURCE_DATE_EPOCH)) \
		-cf $@.new sysupgrade-$(if $(BOARD_NAME),$(BOARD_NAME),$(DEVICE_NAME))
	mv $@.new $@
	rm -r $@.kb
endef

define Build/gl-be9300-factory
	$(TOPDIR)/scripts/mkits-qsdk-ipq-image.sh $@.its \
		$(TOPDIR)/target/linux/qualcommbe/image/gl-be9300-factory.bootscript \
		hlos $(IMAGE_KERNEL) rootfs $@
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) mkimage -f $@.its $@.new
	mv $@.new $@
	rm -f $@.its
endef

define Device/ubnt_u7-pro-xgs
	DEVICE_VENDOR := Ubiquiti
	DEVICE_MODEL := UniFi 7
	DEVICE_VARIANT := Pro XGS
	# Stock U-Boot probes config-a6a4 on this board.
	DEVICE_DTS_CONFIG := config-a6a4
	SOC := ipq5332
	SUPPORTED_DEVICES += ubnt,u7-pro-xgs
	DEVICE_PACKAGES := e2fsprogs f2fsck fitblk mkf2fs \
		kmod-ath12k ath12k-firmware-qcn9274 \
		ipq-wifi-ubnt_u7-pro-xgs kmod-leds-pwm \
		kmod-phy-realtek rtl826x-firmware
	KERNEL := kernel-bin | lzma
	KERNEL_INITRAMFS := kernel-bin | lzma | \
		fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 64k
	KERNEL_INITRAMFS_SUFFIX := .itb
	IMAGE_SIZE := 128m
	IMAGES := sysupgrade.itb
	IMAGE/sysupgrade.itb := append-kernel | \
		fit-inline-rootfs lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | \
		check-size | append-metadata
endef
TARGET_DEVICES += ubnt_u7-pro-xgs

define Device/glinet_gl-be6500
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := GL.iNet
	DEVICE_MODEL := GL-BE6500
	DEVICE_DTS_CONFIG := config@mi01.2
	SOC := ipq5332
	SUPPORTED_DEVICES += gl.inet,gl-be6500
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	KERNEL_INSTALL := 1
	KERNEL_SIZE := 6096k
	IMAGE_SIZE := 25344k
	IMAGES += factory.bin
	IMAGE/factory.bin := append-ubi | append-gl-metadata
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-glinet_gl-be6500 \
		kmod-hwmon-pwmfan kmod-qrtr-smd kmod-rtl837x-dsa
endef
TARGET_DEVICES += glinet_gl-be6500

define Device/glinet_gl-be3600
	# LZMA, not gzip: stock kernel FIT is lzma and the stock U-Boot's
	# decompression support is unverified beyond that (gzip FIT boot-looped
	# in testing).
	$(call Device/FitImageLzma)
	$(call Device/UbiFit)
	DEVICE_VENDOR := GL.iNet
	DEVICE_MODEL := GL-BE3600
	DEVICE_ALT0_VENDOR := GL.iNet
	DEVICE_ALT0_MODEL := Slate 7
	# The shipped U-Boot's board table CONTAINS mi04.1-c2 (verified by
	# strings on a live unit's 0:appsbl: "config@mi04.1-c2"), so bootipq
	# requests that config name from the kernel FIT. (GL's 4.9.x stock
	# kernel FIT carries only config-1, which suggests newer GL uboots ask
	# differently - if a unit with updated uboot loops, revisit with a
	# dual-config FIT.)
	DEVICE_DTS_CONFIG := config@mi04.1-c2
	SOC := ipq5332
	# Two firmware slots (base-files/lib/upgrade/gl-be3600-slot.sh). The
	# first DTS is slot A and what every single-kernel image uses; the
	# second differs only in root= and goes into the tar as kernel-b.
	DEVICE_DTS := ipq5332-gl-be3600 ipq5332-gl-be3600-slotb
	KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
	IMAGE/sysupgrade.bin = sysupgrade-tar | gl-be3600-kernel-b | append-metadata
	# Stock GL firmware identifies as the bare QSDK reference-board compatible,
	# so list it too - it is what lets stock sysupgrade accept factory.bin
	# without -F. Consequence: any other AP-MI04.1-C2 design reporting that
	# compatible will also accept this image. Accepted deliberately for the
	# stock->OpenWrt hop; there is no per-board warning mechanism for it
	# (DEVICE_COMPAT_MESSAGE only fires on a DEVICE_COMPAT_VERSION change).
	SUPPORTED_DEVICES += gl.inet,gl-be3600 qcom,ipq5332-ap-mi04.1-c2
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	KERNEL_INSTALL := 1
	# Inherited from the BE6500. With KERNEL_IN_UBI the kernel lives in a
	# dynamic UBI volume sized by ubinize, so this is a build sanity cap,
	# not a partition size.
	KERNEL_SIZE := 6096k
	# The rootfs MTD is 0x1ec00000 (492 MiB). NAND_SIZE must be set too, or
	# append-ubi ignores IMAGE_SIZE and nothing is enforced at all.
	IMAGE_SIZE := 503808k
	NAND_SIZE := 512m
	IMAGES += factory.bin
	IMAGE/factory.bin := append-ubi | gl-nand-factory | append-gl-metadata
	# Hardware support only. Wi-Fi: 2.4 GHz from the integrated IPQ5332
	# radio, 5 GHz from the QCN6432 running as user PD 2 (ath12k patch 320);
	# the QCN6432 firmware ships via the files/ overlay, so there is no
	# ath12k-firmware-qcn* package to select here. The USB 3.0 host port
	# (dwc3 + M31 HS PHY + the retargeted PCIe0/USB combo uniphy, see the DTS)
	# needs only kmod-usb3/usb-dwc3/usb-dwc3-qcom, which the target adds by
	# default. USB storage, filesystems and modem drivers are left to the
	# image configuration (configs/be3600-extra.config).
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ipq-wifi-glinet_gl-be3600 kmod-hwmon-pwmfan kmod-qrtr-smd
endef
TARGET_DEVICES += glinet_gl-be3600

define Device/glinet_gl-be9300
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := GL.iNet
	DEVICE_MODEL := GL-BE9300
	DEVICE_ALT0_VENDOR := GL.iNet
	DEVICE_ALT0_MODEL := Flint 3
	# Stock U-Boot has no AP-MI01.6 entry in its board->config table, so
	# bootipq falls back to asking for "config-1". Any other name - a
	# board-specific config@mi01.6, or OpenWrt's own default config@1 -
	# fails with "Config not available" and the unit will not boot from
	# eMMC. (BE6500 can use config@mi01.2 because that board IS in the
	# table.)
	DEVICE_DTS_CONFIG := config-1
	SOC := ipq5332
	SUPPORTED_DEVICES += gl.inet,gl-be9300
	IMAGE/factory.bin := append-rootfs | pad-rootfs | pad-to 64k | \
		gl-be9300-factory | append-gl-metadata
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-glinet_gl-be9300 \
		kmod-hwmon-pwmfan kmod-qrtr-smd kmod-rtl837x-dsa \
		kmod-phy-realtek ethtool e2fsprogs f2fsck mkf2fs dumpimage \
		kmod-usb-core kmod-usb2 kmod-usb3 kmod-usb-dwc3 \
		kmod-usb-dwc3-qcom kmod-usb-xhci-hcd kmod-scsi-core \
		kmod-usb-storage kmod-usb-storage-uas kmod-fs-ext4 \
		block-mount blockd usbutils
endef
TARGET_DEVICES += glinet_gl-be9300
