# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright (c) 2026 Venu Gopal
# embed.cmake — write a binary file into a C++ header as a byte array.
#   cmake -DINPUT=<file> -DOUTPUT=<header> -DNAME=<symbol> -P embed.cmake
file(READ "${INPUT}" hex HEX)
string(LENGTH "${hex}" len)
math(EXPR bytes "${len} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," body "${hex}")
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){16})" "\\1\n    " body "${body}")
file(WRITE "${OUTPUT}"
"// Generated from ${INPUT} by cmake/embed.cmake. Do not edit.
#pragma once
#include <cstddef>
alignas(16) inline constexpr unsigned char ${NAME}[${bytes}] = {
    ${body}
};
inline constexpr std::size_t ${NAME}_size = ${bytes};
")
