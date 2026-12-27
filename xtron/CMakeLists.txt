cmake_minimum_required(VERSION 3.16)
project(pico8_xtron C CXX ASM)

set(ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
set(THIRD_PARTY "${ROOT_DIR}/third_party")
set(CODAL_UTILS_LOCATION "${CMAKE_CURRENT_LIST_DIR}/codal_utils.cmake")
set(CODAL_TARGET_PROCESSOR "STM32F4")
set(device.processor "STM32F4")
set(CODAL_VERSION_STRING "xtron-pico8")

set(CPU_FLAGS "-mcpu=cortex-m4 -mthumb -mfloat-abi=softfp -mfpu=fpv4-sp-d16")
set(COMMON_DEFS "-DSTM32F4 -DSTM32F412Rx -include ${CMAKE_CURRENT_LIST_DIR}/codal_extra_definitions.h -include ${THIRD_PARTY}/codal-xtron/inc/localconf.h")

set(CMAKE_C_FLAGS   "${CPU_FLAGS} ${COMMON_DEFS} -O2 -std=gnu99 -fwrapv -ffunction-sections -fdata-sections -Wno-array-bounds -Wno-unused-label -Wno-unused-variable")
set(CMAKE_CXX_FLAGS "${CPU_FLAGS} ${COMMON_DEFS} -O2 -std=gnu++11 -fwrapv -fno-rtti -fno-threadsafe-statics -fno-exceptions -fno-unwind-tables -fno-use-cxa-atexit -ffunction-sections -fdata-sections -Wno-array-bounds -Wno-register")
set(CMAKE_ASM_FLAGS "${CPU_FLAGS} ${COMMON_DEFS} -fno-exceptions -fno-unwind-tables")

set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS} -Wl,--no-wchar-size-warning -Wl,--gc-sections -Wl,--sort-common -Wl,--sort-section=alignment -specs=nosys.specs -specs=nano.specs")

include("${CODAL_UTILS_LOCATION}")
RECURSIVE_FIND_DIR(STM32_CUBE_INC "${THIRD_PARTY}/codal-stm32/stm32cube/stm32f4xx" "*.h")
RECURSIVE_FIND_DIR(STM32_INC      "${THIRD_PARTY}/codal-stm32/inc" "*.h")
RECURSIVE_FIND_DIR(XTRON_INC      "${THIRD_PARTY}/codal-xtron/inc" "*.h")
RECURSIVE_FIND_DIR(XTRON_MOD_INC  "${THIRD_PARTY}/codal-xtron/model" "*.h")
include_directories(${THIRD_PARTY} ${STM32_INC} ${STM32_CUBE_INC} ${XTRON_INC} ${XTRON_MOD_INC})

add_subdirectory("${THIRD_PARTY}/codal-core"  "${CMAKE_BINARY_DIR}/codal-core")
add_subdirectory("${THIRD_PARTY}/codal-stm32" "${CMAKE_BINARY_DIR}/codal-stm32")
add_subdirectory("${THIRD_PARTY}/codal-xtron" "${CMAKE_BINARY_DIR}/codal-xtron")

set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS} -Wl,--no-wchar-size-warning -Wl,--gc-sections -Wl,--sort-common -Wl,--sort-section=alignment -specs=nosys.specs -specs=nano.specs -T\"${CMAKE_CURRENT_LIST_DIR}/stm32f412.ld\"")

set(Z8LUA_DIR "${ROOT_DIR}/runtime/z8lua")
set(Z8LUA_SOURCES
    "${Z8LUA_DIR}/lapi.c"
    "${Z8LUA_DIR}/lauxlib.c"
    "${Z8LUA_DIR}/lbaselib.c"
    "${Z8LUA_DIR}/lcode.c"
    "${Z8LUA_DIR}/lcorolib.c"
    "${Z8LUA_DIR}/lctype.c"
    "${Z8LUA_DIR}/ldebug.c"
    "${Z8LUA_DIR}/ldo.c"
    "${Z8LUA_DIR}/ldump.c"
    "${Z8LUA_DIR}/lfunc.c"
    "${Z8LUA_DIR}/lgc.c"
    "${Z8LUA_DIR}/llex.c"
    "${Z8LUA_DIR}/lmem.c"
    "${Z8LUA_DIR}/lobject.c"
    "${Z8LUA_DIR}/lopcodes.c"
    "${Z8LUA_DIR}/lparser.c"
    "${Z8LUA_DIR}/lpico8lib.c"
    "${Z8LUA_DIR}/lstate.c"
    "${Z8LUA_DIR}/lstring.c"
    "${Z8LUA_DIR}/lstrlib.c"
    "${Z8LUA_DIR}/ltable.c"
    "${Z8LUA_DIR}/ltablib.c"
    "${Z8LUA_DIR}/ltm.c"
    "${Z8LUA_DIR}/lundump.c"
    "${Z8LUA_DIR}/lvm.c"
    "${Z8LUA_DIR}/lzio.c"
)

set_source_files_properties(${Z8LUA_SOURCES} PROPERTIES
    LANGUAGE CXX
    COMPILE_OPTIONS "-std=c++17;-O3;-DLUA_USE_LONGJMP;-fno-exceptions;-fno-rtti;-w"
)
set_source_files_properties("${ROOT_DIR}/runtime/p8_vm.cpp" PROPERTIES
    COMPILE_OPTIONS "-std=c++17;-O3;-fno-exceptions;-fno-rtti"
)

add_executable(pico8_xtron.elf
    "${CMAKE_CURRENT_LIST_DIR}/main.cpp"
    "${ROOT_DIR}/runtime/p8_vm.cpp"
    ${Z8LUA_SOURCES}
)

target_include_directories(pico8_xtron.elf PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${ROOT_DIR}/runtime"
    "${Z8LUA_DIR}"
)

target_link_libraries(pico8_xtron.elf
    -Wl,--start-group
    codal-xtron
    codal-stm32
    codal-core
    -Wl,--end-group
    m
)

add_custom_command(TARGET pico8_xtron.elf POST_BUILD
    COMMAND ${CMAKE_SIZE} pico8_xtron.elf
    COMMAND ${CMAKE_OBJCOPY} -O binary pico8_xtron.elf pico8_xtron.bin
    COMMAND python3 "${ROOT_DIR}/tools/uf2conv.py" -b 0x08010000 -o pico8_xtron.uf2 pico8_xtron.bin
    COMMENT "Generating pico8_xtron.bin and pico8_xtron.uf2"
)
