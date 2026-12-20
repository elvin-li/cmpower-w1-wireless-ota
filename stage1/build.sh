#!/usr/bin/env bash
set -euo pipefail

# Example: SERVER_IP="192 168 1 100" ./build.sh
read -r IP_A IP_B IP_C IP_D <<< "${SERVER_IP:-192 168 1 100}"
SDK="${ESP8266_SDK:-$HOME/.platformio/packages/framework-arduinoespressif8266/tools/sdk}"
CC="${XTENSA_GCC:-$HOME/.platformio/packages/toolchain-xtensa/bin/xtensa-lx106-elf-gcc}"
ESPTOOL="${ESPTOOL:-esptool}"

HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

"$CC" -Os -g -Wpointer-arith -Wno-implicit-function-declaration -Wl,-EL \
  -fno-inline-functions -nostdlib -mlongcalls -mtext-section-literals -ffunction-sections -fdata-sections \
  -DICACHE_FLASH -D__ets__ -DLWIP_OPEN_SRC -DFPM_DEFAULT -DOPENSDK -DTCP_MSS=536 -DLWIP_IPV6=0 -DLWIP_FEATURES=1 \
  -DSERVER_IP_A="$IP_A" -DSERVER_IP_B="$IP_B" -DSERVER_IP_C="$IP_C" -DSERVER_IP_D="$IP_D" \
  -I"$HERE" -I"$SDK/include" -I"$SDK/lwip2/include" -I"$SDK/libc/xtensa-lx106-elf/include" \
  -c stage1.c -o stage1.o

for slot in 1 2; do
  "$CC" -T"$HERE/nonos_user${slot}_fixed.ld" -nostdlib -Wl,--no-check-sections -u call_user_start -Wl,-static \
    -Wl,--gc-sections -Wl,-Map="user${slot}.map" \
    -L"$SDK/lib/NONOSDK221" -L"$SDK/lib" -L"$SDK/ld" -L"$HERE" \
    -Wl,--start-group stage1.o -lmain -lnet80211 -lwpa -lpp -lphy -llwip2-536 -lcrypto -lwpa2 -lstdc++ -lm -lc -lgcc -lhal -Wl,--end-group \
    -o "user${slot}.elf"
  "$ESPTOOL" --chip esp8266 elf2image --version 2 -fm dio -ff 40m -fs 4MB -o "stage1_user${slot}.bin" "user${slot}.elf"
done

ls -lh stage1_user1.bin stage1_user2.bin
