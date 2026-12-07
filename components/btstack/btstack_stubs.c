/**
 * @file btstack_stubs.c
 * @brief BTstack 上游 ESP32 port 的 Classic-only 链接桩
 *
 * btstack_port_esp32.c 在 Nordic 芯片分支里无条件引用 gap_random_address_set()，
 * 但 S31 是 Classic-only、不会走这个分支；这里提供强符号让链接通过，运行期
 * 由 Espressif 厂商分支跳过。
 */

#include <stdint.h>

/* 与 gap.h 的 void gap_random_address_set(const bd_addr_t addr) ABI 一致；
   不 include gap.h，避免把 BLE 头拉进 Classic-only 构建。 */
void gap_random_address_set(const uint8_t *addr)
{
    (void)addr;
}
