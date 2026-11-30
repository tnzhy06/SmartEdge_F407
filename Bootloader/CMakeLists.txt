cmake_minimum_required(VERSION 3.22)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release")
endif()

set(CMAKE_PROJECT_NAME SmartEdge_F407_Boot)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

project(${CMAKE_PROJECT_NAME} C ASM)
message(STATUS "Bootloader build type: ${CMAKE_BUILD_TYPE}")

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

# 复用仓库已有的 STM32F4xx HAL 极小子集（仅 RCC/GPIO/UART/FLASH/IWDG/PWR/CORTEX，不引入 RTOS/LwIP/FatFs）
set(BOOT_HAL_SOURCES
    "${REPO_ROOT}/startup_stm32f407xx.s"
    "${REPO_ROOT}/Core/Src/system_stm32f4xx.c"
    "${REPO_ROOT}/Core/Src/syscalls.c"
    "${REPO_ROOT}/Core/Src/sysmem.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_cortex.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_dma.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rcc.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rcc_ex.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_pwr.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_pwr_ex.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_gpio.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_flash.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_flash_ex.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_uart.c"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_iwdg.c"
)

# 自研共享 OTA 协议与 Bootloader 核心源码（严格启用 -Wall -Wextra 零警告）
set(BOOT_USER_SOURCES
    "${REPO_ROOT}/Common/Src/ota_crc.c"
    "${REPO_ROOT}/Common/Src/ota_format.c"
    "${REPO_ROOT}/Common/Src/ota_sha256.c"
    Src/boot_it.c
    Src/boot_uart.c
    Src/boot_flash.c
    Src/boot_meta.c
    Src/boot_ymodem.c
    Src/boot_main.c
)

add_executable(${CMAKE_PROJECT_NAME}
    ${BOOT_HAL_SOURCES}
    ${BOOT_USER_SOURCES}
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    Inc
    "${REPO_ROOT}/Common/Inc"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Inc"
    "${REPO_ROOT}/Drivers/STM32F4xx_HAL_Driver/Inc/Legacy"
    "${REPO_ROOT}/Drivers/CMSIS/Device/ST/STM32F4xx/Include"
    "${REPO_ROOT}/Drivers/CMSIS/Include"
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    USE_HAL_DRIVER
    STM32F407xx
    $<$<CONFIG:Debug>:DEBUG>
)

set_source_files_properties(${BOOT_USER_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra"
)

set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/linker/STM32F407_BOOT.ld"
    ADDITIONAL_CLEAN_FILES "${CMAKE_PROJECT_NAME}.map;${CMAKE_PROJECT_NAME}.bin"
)

# 构建完成后自动生成裸二进制 SmartEdge_F407_Boot.bin 供合并产线镜像或 ST-Link 烧录
add_custom_command(TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${CMAKE_PROJECT_NAME}>
            "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
    COMMENT "Generating ${CMAKE_PROJECT_NAME}.bin"
)
