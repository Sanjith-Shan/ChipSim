# ChipSim U-Boot script: run the bare-metal test (baremetal/). Compiled to
# $CHIPSIM_WORK/out/boot-baremetal.scr; scripts/run_boot.sh baremetal loads it at 0x40C00000
# and the test binary at 0x41000000.
# Entry state for the test: EL2 (non-secure), MMU and caches OFF (turned off here so the test
# starts from a clean architectural state), DAIF masked, x0 = argc-1 = 0, x1 = argv.
echo "chipsim: go 0x41000000 (bare-metal test, EL2, MMU/caches off)"
dcache off
icache off
go 0x41000000
echo "chipsim: bare-metal test returned"
