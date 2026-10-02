# ChipSim U-Boot script: boot Linux. Compiled to $CHIPSIM_WORK/out/boot-linux.scr by
# scripts/build_uboot.sh; scripts/run_boot.sh linux loads it at 0x40C00000 (see boot/README.md).
#   0x42000000  Linux Image (arm64 booti image, 2 MiB aligned, run in place)
#   0x48000000  initramfs, wrapped as a legacy U-Boot ramdisk image so booti knows its size
#   fdtcontroladdr  U-Boot's copy of the DTB that QEMU generated at 0x40000000 and TF-A BL2
#                   patched (PSCI node); booti copies it again and adds /chosen.
# Extra kernel arguments can be appended per run: run_boot.sh writes them into
# the U-Boot env variable chipsim_bootargs via a generated script, see run_boot.sh --append.
echo "chipsim: booti Image@0x42000000 initrd@0x48000000 fdt@${fdtcontroladdr}"
setenv bootargs "console=ttyAMA0 earlycon=pl011,0x09000000 ${chipsim_bootargs}"
booti 0x42000000 0x48000000 ${fdtcontroladdr}
echo "chipsim: booti returned, Linux did not start"
