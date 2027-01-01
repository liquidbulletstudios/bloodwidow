#!/bin/bash
# Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
# Source available, not open source: LICENSE.txt in the project root says what is allowed.
# Turns record.hlsl into record_dxbc.inc for record_win.c. Only needed after changing the shaders.
cd "$(dirname "$0")" || exit 1
fxc=$(ls -d "/c/Program Files (x86)/Windows Kits/10/bin/"10.*/x64/fxc.exe | tail -1)
echo "// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved." > record_dxbc.inc
echo "// Source available, not open source: LICENSE.txt in the project root says what is allowed." >> record_dxbc.inc
echo "// Made by build-record.sh from record.hlsl. Don't edit." >> record_dxbc.inc
for n in quad_vs screen_ps pointer_ps luma_ps chroma_ps; do
    t=ps_5_0; [ $n = quad_vs ] && t=vs_5_0
    MSYS_NO_PATHCONV=1 "$fxc" /nologo /O3 /Qstrip_reflect /Qstrip_debug /T $t /E $n /Vn film_$n /Fh one.tmp record.hlsl || exit 1
    sed -n '/^const BYTE/,$p' one.tmp | sed 's/^const/static const/' | tr -d ' \r' | sed 's/^staticconstBYTE/static const BYTE /' >> record_dxbc.inc
done
rm -f one.tmp
