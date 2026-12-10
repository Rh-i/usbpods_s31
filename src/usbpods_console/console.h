/*
 * console.h — USBPods CDC 行命令控制台。
 *
 * 负责行缓冲、命令分发、状态/诊断输出和异步事件打印。命令实现按功能
 * 分组放在 console_bt.c、console_codec.c、console_diag.c 中。
 */
#ifndef USBPODS_CONSOLE_H
#define USBPODS_CONSOLE_H

#include <stdbool.h>

void console_init(void);        /* registers the key handler (call at startup) */
void console_key(char cmd);     /* one keystroke from the console transport    */
void console_show_menu(void);   /* the user menu ('h')                         */
void console_disconnect(void);  /* drop the current link from the console      */

#endif /* USBPODS_CONSOLE_H */
