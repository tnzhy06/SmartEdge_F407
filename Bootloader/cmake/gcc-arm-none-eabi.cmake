# -----------------------------------------------------------------------------
# File: Bootloader/cmake/gcc-arm-none-eabi.cmake
# Independent ARM GCC toolchain configuration for SmartEdge_F407 Bootloader
# -----------------------------------------------------------------------------
set(CMAKE_SYSTEM_NAME               Generic)
set(CMAKE_SYSTEM_PROCESSOR          arm)

set(CMAKE_C_COMPILER_ID             GNU)
set(CMAKE_ASM_COMPILER_ID           GNU)

set(TOOLCHAIN_PREFIX                arm-none-eabi-)
set(CMAKE_C_COMPILER                ${TOOLCHAIN_PREFIX}gcc)
set(CMAKE_ASM_COMPILER              ${CMAKE_C_COMPILER})
set(CMAKE_OBJCOPY                   ${TOOLCHAIN_PREFIX}objcopy)
set(CMAKE_SIZE                      ${TOOLCHAIN_PREFIX}size)

set(CMAKE_EXECUTABLE_SUFFIX_ASM     ".elf")
set(CMAKE_EXECUTABLE_SUFFIX_C       ".elf")
set(CMAKE_TRY_COMPILE_TARGET_TYPE   STATIC_LIBRARY)

set(TARGET_FLAGS "-mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard")

set(CMAKE_C_FLAGS_INIT "${TARGET_FLAGS} -Wall -fdata-sections -ffunction-sections")
set(CMAKE_ASM_FLAGS_INIT "${TARGET_FLAGS} -x assembler-with-cpp -MMD -MP")

set(CMAKE_C_FLAGS_DEBUG_INIT "-Og -g3")
set(CMAKE_C_FLAGS_RELEASE_INIT "-Os -g0")

set(BOOT_LD_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/../linker/STM32F407_BOOT.ld")
set(BOOT_LINKER_FLAGS "${TARGET_FLAGS} -T \"${BOOT_LD_SCRIPT}\"")
set(BOOT_LINKER_FLAGS "${BOOT_LINKER_FLAGS} --specs=nano.specs -Wl,-Map=SmartEdge_F407_Boot.map")
set(BOOT_LINKER_FLAGS "${BOOT_LINKER_FLAGS} -Wl,--gc-sections -z noexecstack -Wl,--print-memory-usage")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${BOOT_LINKER_FLAGS}")
