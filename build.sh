#!/bin/bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
LILU="${LILU_DIR:-$HERE/../Lilu/Lilu}"
MKSDK="${MAC_KERNEL_SDK_DIR:-$HERE/../MacKernelSDK}"
OUT="$HERE/Release"

if [ ! -d "$LILU" ]; then
    echo "Cloning Lilu..."
    git clone --depth 1 https://github.com/acidanthera/Lilu.git "$HERE/Lilu_repo"
    LILU="$HERE/Lilu_repo/Lilu"
fi

if [ ! -d "$MKSDK" ]; then
    echo "Cloning MacKernelSDK..."
    git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git "$HERE/MacKernelSDK"
    MKSDK="$HERE/MacKernelSDK"
fi

rm -rf "$OUT/WhateverXeAudio.kext"
mkdir -p "$OUT/WhateverXeAudio.kext/Contents/MacOS"

FLAGS=(-arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -mkernel -nostdinc
       -I"$MKSDK/Headers" -I"$LILU" -I"$LILU/Headers"
       -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DPRODUCT_NAME=WhateverXeAudio -DMODULE_VERSION=1.0.0
       -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 -Wall -Wno-unused-parameter -g0)

echo "Compiling wxea.cpp..."
xcrun clang++ "${FLAGS[@]}" -c "$HERE/src/wxea.cpp" -o "$OUT/wxea.o"

echo "Compiling plugin_start.cpp..."
xcrun clang++ "${FLAGS[@]}" -c "$LILU/Library/plugin_start.cpp" -o "$OUT/plugin_start.o"

echo "Linking WhateverXeAudio.kext binary..."
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/universal" -lkmodc++ -lkmod \
  "$OUT/wxea.o" "$OUT/plugin_start.o" -o "$OUT/WhateverXeAudio.kext/Contents/MacOS/WhateverXeAudio"

cp "$HERE/src/Info.plist" "$OUT/WhateverXeAudio.kext/Contents/Info.plist"
rm -f "$OUT/wxea.o" "$OUT/plugin_start.o"

(cd "$OUT" && rm -f WhateverXeAudio-v1.0.0-macOS-Sequoia-Tahoe.zip && zip -rq WhateverXeAudio-v1.0.0-macOS-Sequoia-Tahoe.zip WhateverXeAudio.kext)

echo "WhateverXeAudio.kext successfully built at: $OUT/WhateverXeAudio.kext"
shasum -a 256 "$OUT/WhateverXeAudio.kext/Contents/MacOS/WhateverXeAudio"
