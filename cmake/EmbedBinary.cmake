# Pure CMake binary-to-C-header embedder (zero external scripting dependencies).
# Usage: cmake -DINPUT_FILE=<path> -DOUTPUT_FILE=<path> -DSYMBOL_NAME=<name> -P EmbedBinary.cmake

file(READ "${INPUT_FILE}" HEX_CONTENT HEX)
string(LENGTH "${HEX_CONTENT}" HEX_LEN)
math(EXPR BYTE_COUNT "${HEX_LEN} / 2")

string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," C_ARRAY "${HEX_CONTENT}")

file(WRITE "${OUTPUT_FILE}"
"#pragma once\n"
"#include <stdint.h>\n"
"// Auto-generated from ${INPUT_FILE} (${BYTE_COUNT} bytes)\n"
"static const uint8_t ${SYMBOL_NAME}[${BYTE_COUNT}] = {\n"
"${C_ARRAY}\n"
"};\n"
)
