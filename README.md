# HeliosKernel — Galaxy A07 (SM-A075F / MT6789)

This build targets the 4 GB RAM configuration. Its memory profile uses a
ZRAM-friendly swap default (`vm.swappiness=100`, `page_cluster=0`) and earlier
writeback thresholds (`dirty_background_ratio=5`, `vm_dirty_ratio=15`). Android
init may override runtime VM sysctls after boot.

CPU/GPU changes already in this branch retain the `schedutil` governor and
Cortex-A76 tuning, expose CPU/GPU voltage offsets with a stock-voltage default,
and enable the stock-signed 1100 MHz GPU OPP while preserving AVS and the
85 °C thermal ceiling.

########################################################################################################
1. How to Build
   - get Toolchain
      Get the proper toolchain packages from AOSP or CodeSourcery or ETC.
      (https://opensource.samsung.com/uploadSearch?searchValue=Galaxy-A17)
      Please unzip the toolchain file in the path where build_kernel.sh is located.

   - Set Build Environment and Export Target Config
      $ cd kernel-5.10
      $ python scripts/gen_build_config.py --kernel-defconfig a17_00_defconfig
                                            --kernel-defconfig-overlays "entry_level.config"
                                            -m user -o ../out/target/product/a17/obj/KERNEL_OBJ/build.config

      $ export ARCH=arm64
      $ export CROSS_COMPILE="aarch64-linux-gnu-"
      $ export CROSS_COMPILE_COMPAT="arm-linux-gnueabi-"
      $ export OUT_DIR="../out/target/product/a17/obj/KERNEL_OBJ"
      $ export DIST_DIR="../out/target/product/a17/obj/KERNEL_OBJ"
      $ export BUILD_CONFIG="../out/target/product/a17/obj/KERNEL_OBJ/build.config"

   - To Build
      $ cd ../kernel
      $ ./build/build.sh

2. Output Files
   - Kernel : out/target/product/a17/obj/KERNEL_OBJ/kernel-5.10/arch/arm64/boot/Image.gz
   - module : out/target/product/a17/obj/KERNEL_OBJ/*.ko

3. How to Clean
   $ make clean
########################################################################################################
