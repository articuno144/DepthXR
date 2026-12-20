# Third-party software notices

DepthXR is released under the MIT License in `LICENSE`. Its two binaries, `DepthXR.addon64` and `DepthXRHost.exe`, also contain code from the projects below. Their sources are vendored under `third_party/`. The release ZIP holds the license texts in its `licenses/` folder.

## ReShade add-on API headers

The headers in `third_party/reshade/include` are compiled into `DepthXR.addon64`.

They are licensed under `BSD-3-Clause OR MIT`. Copyright (C) 2021 Patrick Mours. `reshade_overlay.hpp` also carries Copyright (C) 2014-2026 Omar Cornut. The BSD-3-Clause text is `third_party/reshade/LICENSE.md`. The release ZIP has it as `licenses/reshade/LICENSE.md`.

https://github.com/crosire/reshade

## Dear ImGui headers

`imgui.h` and `imconfig.h` in `third_party/imgui` are compiled into `DepthXR.addon64`.

They are licensed under the MIT License. Copyright (c) 2014-2025 Omar Cornut. The license text is `third_party/imgui/LICENSE.txt`. The release ZIP has it as `licenses/imgui/LICENSE.txt`.

https://github.com/ocornut/imgui

## Khronos OpenXR SDK

The OpenXR headers and the OpenXR loader in `third_party/openxr` are compiled into `DepthXRHost.exe`. The loader is linked statically.

The headers and the loader sources are licensed under `Apache-2.0 OR MIT`. The generated loader sources carry a second notice that names `Apache-2.0` alone. Copyright (c) 2017-2026 The Khronos Group Inc. Copyright (c) 2017-2019 Valve Corporation. Copyright (c) 2017-2019 LunarG, Inc. Copyright (c) 2019 Collabora, Ltd.

The Apache-2.0 text is `third_party/openxr/LICENSE` and the MIT text is `third_party/openxr/LICENSES/MIT.txt`. The release ZIP has them as `licenses/openxr/LICENSE` and `licenses/openxr/LICENSES/MIT.txt`.

https://github.com/KhronosGroup/OpenXR-SDK

## JsonCpp

The OpenXR loader builds the JsonCpp sources in `third_party/openxr/src/external/jsoncpp`, so they are compiled into `DepthXRHost.exe`.

JsonCpp is available under the MIT License. Where the law recognizes a public domain dedication, you may treat it as public domain instead. Copyright (c) 2007-2010 Baptiste Lepilleur and The JsonCpp Authors. `json_reader.cpp` also carries Copyright (C) 2016 InfoTeCS JSC. The terms are in `third_party/openxr/src/external/jsoncpp/LICENSE`. The release ZIP has them as `licenses/jsoncpp/LICENSE`.

https://github.com/open-source-parsers/jsoncpp

## nlohmann/json

`third_party/nlohmann/json.hpp` is compiled into both binaries.

It is licensed under the MIT License. Copyright (c) 2013-2023 Niels Lohmann. The header also holds code from four other sources and names each one next to its code.

- Hedley, Copyright 2016-2021 Evan Nemerson
- A part of Abseil, Copyright 2018 The Abseil Authors, taken from an Apache-2.0 project
- A UTF-8 decoder, Copyright 2008-2009 Björn Hoehrmann
- The Grisu2 implementation, Copyright 2009 Florian Loitsch

The license text is `third_party/nlohmann/LICENSE.MIT`. The release ZIP has it as `licenses/nlohmann/LICENSE.MIT`. The Apache-2.0 text for the Abseil part is the one listed for the OpenXR SDK above.

https://github.com/nlohmann/json

## stb_image_write

`third_party/stb/stb_image_write.h` is compiled into `DepthXRHost.exe`.

It is available under the MIT License or as public domain under the Unlicense, whichever you prefer. Copyright (c) 2017 Sean Barrett. The terms are at the end of the header. The release ZIP has them as `licenses/stb/LICENSE.txt`.

https://github.com/nothings/stb
