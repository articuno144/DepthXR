# Converts HLSL file into a C++ char array header (avoids MSVC 16KB string literal limit C2026)
file(READ "${INPUT_HLSL}" HLSL_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," HLSL_BYTES "${HLSL_HEX}")
file(WRITE "${OUTPUT_HPP}"
"#pragma once\n"
"namespace depthxr {\n"
"inline constexpr const char kStereoDibrHlslSource[] = {\n"
"${HLSL_BYTES}0x00\n"
"};\n"
"} // namespace depthxr\n"
)
