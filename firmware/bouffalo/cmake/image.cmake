# The vendor tool assumes an OTA backup slot when passed --ptfile. This
# example has one firmware slot, so process headers and encode the SDK table
# separately, validating every Flash range before emitting both table banks.
add_custom_command(TARGET combine POST_BUILD
    COMMAND ${BL_FW_POST_PROC} --chipname=${MPX_BOARD} --imgfile=${BIN_FILE}
        --boot2file=${BFLB_BOOT2_FILE} --appkeys=shared
    COMMAND python3 ${MPX_ROOT}/tools/partition_image.py
        ${MPX_BOARD_ROOT}/config/${MPX_FLASH_MIB}M.toml ${MPX_FLASH_MIB}
        ${BIN_FILE} ${CMAKE_CURRENT_BINARY_DIR}/build_out/partition.bin
)
