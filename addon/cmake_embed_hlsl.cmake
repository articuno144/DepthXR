# Converts HLSL file into a C++ char array header (avoids MSVC 16KB string literal limit C2026)
file(READ "${INPUT_HLSL}" HLSL_HEX HEX)
# D3DCompile rejects a UTF-8 byte order mark, and some editors add one when they save.
string(REGEX REPLACE "^efbbbf" "" HLSL_HEX "${HLSL_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," HLSL_BYTES "${HLSL_HEX}")
file(WRITE "${OUTPUT_HPP}"
"#pragma once\n"
"namespace depthxr {\n"
"inline constexpr unsigned char kStereoDibrHlslSource[] = {\n"
"${HLSL_BYTES}\n"
"};\n"
"} // namespace depthxr\n"
)
