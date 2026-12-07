/**
 * @file btstack_port.c
 * @brief BTstack ESP32 平台层的 C 转接
 *
 * 上游 btstack_port_esp32.c 提供 btstack_init()（内存池/run loop/HCI/TLV）；
 * V1 引擎的 btstack_main() 注册 A2DP/AVRCP/SDP 并上电。
 */

#include "btstack_port.h"

#include "btstack_config.h"

/* 上游 port/esp32/components/btstack/btstack_port_esp32.c 提供 */
extern uint8_t btstack_init(void);

/* V1 A2DP Source 引擎（code/device/bt/btstack_avdtp_source.c）提供 */
extern int btstack_main(int argc, const char *argv[]);

uint8_t usbpods_btstack_init(void)
{
    const uint8_t status = btstack_init();
    if (status != 0U)
    {
        return status;
    }

    return (btstack_main(0, NULL) == 0) ? 0U : 1U;
}

void usbpods_btstack_power_on(void)
{
    /* btstack_main() 内部已经 hci_power_control(HCI_POWER_ON)；
       保留空实现供旧调用点兼容。 */
}
