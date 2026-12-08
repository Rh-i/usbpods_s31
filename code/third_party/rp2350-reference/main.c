#include "btstack_run_loop.h"
#include "pico/cyw43_arch.h"
#include "pico/cyw43_driver.h" /* cyw43_set_pins_wl（通用无线探测） */
#include "pico/stdio_uart.h"   /* 早期启动的同步 UART 控制台 */
#include "pico/stdlib.h"

#include "btstack/btstack_avdtp_source.h"
#include "btstack/btstack_hci.h"
#include "btstack/btstack_sink_relay.h"

#include "pico/stdlib.h"
#include <stdio.h>

#include "pico/multicore.h"

#include "btstack_event.h"

#include "hardware/clocks.h"
#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/qmi.h" /* 按板卡设置的 QSPI 分频（微雪板） */
#include "hardware/structs/sio.h"
#include "hardware/structs/xip_ctrl.h" /* 缓存命中计数器（探测用） */
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/vreg.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h" /* rom_func_lookup_inline（安全拉低 CS） */

#include "pico/flash.h"
#include "pico_w_led.h"
#include "settings.h"
#include "tinyusb/uac.h"
#include "version.h"


/* Boot2 重入，且不刷新缓存——见下方 SAFE-YANK。RP2350 上可调用的
   flash 初始化代码位于 BOOTRAM_BASE（ROM 在启动时复制到那里），
   而不是像 RP2040 那样位于 XIP_BASE（把 flash 镜像头当代码执行会
   触发 UNDEFINSTR 启动循环）。这与 SDK 自己的
   flash_init_boot2_copyout 使用同一份源码。 */
static uint32_t boot2_ram_copy[64];
static void     safe_yank_init(void)
{
  memcpy(boot2_ram_copy, (const void *)BOOTRAM_BASE, 256);
}
static void __no_inline_not_in_flash_func(xip_mode_restore)(void)
{
  rom_connect_internal_flash_fn ci =
    (rom_connect_internal_flash_fn)rom_func_lookup_inline(ROM_FUNC_CONNECT_INTERNAL_FLASH);
  rom_flash_exit_xip_fn ex =
    (rom_flash_exit_xip_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_EXIT_XIP);
  ci();
  ex();
  ((void (*)(void))((uintptr_t)boot2_ram_copy + 1))(); /* thumb 位 */
}

void qmi_regs_dump(void)
{
  printf("[qmi] m0 timing=0x%08lx rcmd=0x%08lx rfmt=0x%08lx\n",
         (unsigned long)qmi_hw->m[0].timing,
         (unsigned long)qmi_hw->m[0].rcmd,
         (unsigned long)qmi_hw->m[0].rfmt);
  uint32_t hit = xip_ctrl_hw->ctr_hit, acc = xip_ctrl_hw->ctr_acc;
  printf("[xip] ctrl=0x%08lx hit=%lu acc=%lu (%lu%% hit since last dump)\n",
         (unsigned long)xip_ctrl_hw->ctrl,
         (unsigned long)hit,
         (unsigned long)acc,
         (unsigned long)(acc ? (uint64_t)hit * 100 / acc : 0));
  xip_ctrl_hw->ctr_hit = 0;
  xip_ctrl_hw->ctr_acc = 0;
}

static bool __no_inline_not_in_flash_func(get_bootsel_button)()
{
  const uint CS_PIN_INDEX = 1;

  // 必须关中断：中断处理程序可能位于 flash 中，而我们即将
  // 临时禁用 flash 访问！
  uint32_t flags = save_and_disable_interrupts();

  // 将片选置为高阻（Hi-Z）
  hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                  GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  // 注意：此刻不能调用任何位于 flash 中的 sleep 函数
  for (volatile int i = 0; i < 1000; ++i)
    ;

  // SIO 中的 HI GPIO 寄存器可以观测并控制 6 个 QSPI 引脚。
  // 注意：按键按下时会把该引脚拉低。
#if PICO_RP2040
#  define CS_BIT (1u << 1)
#else
#  define CS_BIT SIO_GPIO_HI_IN_QSPI_CSN_BITS
#endif
  bool button_state = !(sio_hw->gpio_hi_in & CS_BIT);

  // 必须恢复片选状态，否则返回 flash 中的代码后会出大问题！
  hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                  GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  /* SAFE-YANK：CS 上的毛刺可能让 flash 退出连续读模式——下一次
     XIP 取指就会读到垃圾数据，CPU 会卡在无效循环里（挂起取证：
     在 "aacEncEncode" 内部自旋，IRQ 仍存活）。在不触碰 XIP 缓存的
     前提下重新建立该模式：flash 内容没有变化，缓存行仍然有效。
     （第一次尝试用了 flash_do_cmd——它每 20 ms 刷新一次缓存，
     把 FDK 解码器的整张表每秒驱逐 50 次：两块板上的中继解码吞吐
     都跌到约 15%。这里绝不能刷新缓存。） */
  xip_mode_restore();

  restore_interrupts(flags);

  return button_state;
}

static uint8_t btn_mode(void)
{
  uint8_t m = settings()->btn_mode;
  return (m >= 1 && m <= 4) ? m : 1; /* 0/无效值 = 默认音量模式 */
}

void on_single_press(void)
{
  printf("key pressed short (single tap)!\n");
  if (!get_a2dp_connected_flag())
  {
    a2dp_source_wedge_clear(); /* 按键按下代表用户意图；在无头
                                  适配器上，这是从卡死刹车状态
                                  恢复的唯一途径 */
    a2dp_source_reconnect();
    return;
  }
  switch (btn_mode())
  {
    case 1:
      increase_vol_by_key();
      break;
    case 2:
    { /* 把控制台的 'k' 键映射到按键：挂起 -> 重新生成
        序列号/时间戳/编码器 -> 重启（AirPods 静音恢复） */
      extern void a2dp_source_apply_eld_rate(void);
      printf("button: stream reset\n");
      a2dp_source_apply_eld_rate();
      break;
    }
    case 3:
      usb_hid_consumer(0x00CD);
      break; /* 向主机发送播放/暂停 */
    default:
      break; /* 4：无动作 */
  }
}

void on_double_press(void)
{
  if (!get_allow_switch_slot())
  {
    decrease_vol_by_key();
    return;
  }
  uint8_t currect_slot = read_uint8_last_flash();
  if (currect_slot == 0x1)
  {
    printf("switch to slot 2!\n");
    led_set_mode(LED_CONN_SLOT2);
    write_uint8_last_flash(0x2);
  }
  else
  {
    printf("switch to slot 1!\n");
    led_set_mode(LED_CONN_SLOT1);
    write_uint8_last_flash(0x1);
  }
  get_link_keys();
  printf("key pressed double!\n");
}

void on_long_press(void)
{
  printf("key pressed long!\n");
  if (get_a2dp_connected_flag())
  {
    /* 连接状态下，长按绝不能断开/配对——过去误触长按会
       清空槽位并开始扫描。
       模式 1 下作为音量减；其他模式忽略。 */
    if (btn_mode() == 1)
      decrease_vol_by_key();
    return;
  }
  avdtp_disconnect_and_scan();
}

// ---------- 参数 ----------
#define DEBOUNCE_US 5000          // 5 ms
#define SHORT_PRESS_MIN_US 100000 // 100 ms
#define LONG_PRESS_MIN_US 1000000 // 1  s
#define DOUBLE_WINDOW_US 500000   // 500 ms

// ---------- 状态 ----------
static bool     debounced_state = false; // 最近一次稳定电平
static uint64_t last_edge_us    = 0;     // 最近一次电平变化的时间
static uint64_t press_start_us  = 0;     // 本次按下开始的时间
static uint64_t last_release_us = 0;     // 上一次释放结束的时间
static uint8_t  tap_counter     = 0;

// 每 1 ms 调用一次
void check_bootsel_state(void)
{
  bool     raw = get_bootsel_button(); // true == 按下
  uint64_t now = time_us_64();

  // --- 消抖 ---
  if (raw != debounced_state)
  {
    if (now - last_edge_us >= DEBOUNCE_US)
    {
      debounced_state = raw;
      last_edge_us    = now;

      if (debounced_state)
      { // -------- 按下 --------
        press_start_us = now;
      }
      else
      { // -------- 释放 ------
        uint64_t press_len = now - press_start_us;

        // 判断本次按键的类型
        if (press_len >= LONG_PRESS_MIN_US)
        {
          on_long_press();
          tap_counter = 0; // 长按单独处理
        }
        else if (press_len >= SHORT_PRESS_MIN_US)
        {
          tap_counter++;
          if (tap_counter == 1)
          {
            last_release_us = now; // 开始双击窗口
          }
          else if (tap_counter == 2 && (now - last_release_us) <= DOUBLE_WINDOW_US)
          {
            on_double_press();
            tap_counter = 0;
          }
        }
      }
    }
  }

  // 超时：判定为单击
  if (tap_counter == 1 && (now - last_release_us) > DOUBLE_WINDOW_US)
  {
    on_single_press();
    tap_counter = 0;
  }
}


/* scratch[7]：看门狗触发时，哪一个 IRQ 侧处理程序正在运行
   （0xN0 = 进入，0xNF = 正常退出）。第 5 阶段的挂起属于 IRQ 侧——
   这能把范围缩小到具体处理程序。 */
bool usb_timer_callback(repeating_timer_t *rt)
{
  /* 这里不写 scratch[7]：该 IRQ 每 500 us 抢占一次低优先级 BT
     工作线程，会掩盖正在自旋的 BT 处理程序的标记（确实如此——
     每次判定都读成 0x1F）。USB 存活状态由 scratch[3] 负责。 */
  watchdog_hw->scratch[3]++; /* 主循环上次运行以来的 tick 数：
                                主循环每轮清零。看门狗触发时
                                ~4000 = IRQ 仍存活而主循环饿死
                                （卡在线程代码）；~0 = 所有
                                中断都已死（硬挂起 / IRQ 被关闭）。 */
  tinyusb_task();
  return true;
}

bool bootsel_timer_callback(repeating_timer_t *rt)
{
  (void)rt;
  check_bootsel_state();
  return true; // 保持周期触发
}

// 崩溃取证（从主工程移植并加固）：HardFault 会把出错的 PC/LR/CFSR
// 存入看门狗 scratch 并重启；下次启动时打印出来，供 addr2line 使用。
// 先写标记，这样即使发生双重故障（SP 无效）也仍能报告 "HARD FAULT"。
#define CRASH_MARK_HARDFAULT 0xDEADFA17u
#define CRASH_MARK_PANIC 0xDEADFA1Cu

/* panic 取证：PICO_PANIC_FUNCTION 会把所有 SDK/TinyUSB 的 panic()
   路由到这里。原版路径只是断点（= 静默的 HARD FAULT 报告，PC/LR
   都指向 panic 内部——毫无用处）。这里改为记录是谁 panic（SDK 的
   shim 会把调用者的 LR 压到 [sp]）、格式字符串（flash 指针：下次
   启动仍可读）和第一个可变参数，然后重启。
   这里不能 printf——panic 可能在 IRQ 上下文中触发，此时没有东西
   会刷新输出。 */
void __attribute__((noreturn, used)) usbpods_panic_c(const char *fmt, uint32_t caller, uint32_t arg0)
{
  watchdog_hw->scratch[0] = CRASH_MARK_PANIC;
  watchdog_hw->scratch[1] = caller;
  watchdog_hw->scratch[2] = (uint32_t)(uintptr_t)fmt;
  watchdog_hw->scratch[4] = arg0;
  hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_TRIGGER_BITS);
  while (1)
    tight_loop_contents();
}
void __attribute__((naked, noreturn)) usbpods_panic(const char *fmt, ...)
{
  pico_default_asm_volatile(
    "mov r2, r1\n"   /* 第一个可变参数（例如端点地址）      */
    "ldr r1, [sp]\n" /* panic() 压入的 {lr} = 真正的调用者 */
    "b   usbpods_panic_c\n");
}

/* 复位原因暂存：启动打印会在 CDC 重连窗口丢失，所以 'R' 调试转储
   会重新打印这些信息。0 = 正常，1 = 看门狗，2 = HardFault。 */
uint32_t last_fault_pc, last_fault_lr, last_fault_cfsr;
uint8_t  last_reset_kind;
uint8_t  last_hang_phase; /* scratch[6] 快照：主循环卡在哪一步 */
uint8_t  last_hang_irq;   /* scratch[7]：0x10 USB 任务 0x20 BOOTSEL 0x30 发送泵（0xNF = 正常退出） */
uint32_t last_hang_ticks; /* scratch[3]：饿死窗口期间的 USB IRQ tick 数 */

void __not_in_flash_func(hardfault_c)(uint32_t *sp)
{
  watchdog_hw->scratch[0] = CRASH_MARK_HARDFAULT;
  /* 只有当出错 SP 看起来位于 SRAM 内时才读取栈帧——溢出失控后
     它可能指向 SRAM 之外，此时在这里再次出错会让处理程序无限
     循环，而不是重启。 */
  if ((uintptr_t)sp >= 0x20000000u && (uintptr_t)sp <= 0x20081F00u)
  {
    watchdog_hw->scratch[1] = sp[6]; /* 压栈的 PC */
    watchdog_hw->scratch[2] = sp[5]; /* 压栈的 LR */
  }
  watchdog_hw->scratch[4] = (*(volatile uint32_t *)0xE000ED28u & 0x0FFFFFFFu) | (*(volatile uint32_t *)0xD0000000u << 28);
  hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_TRIGGER_BITS);
  while (1)
    tight_loop_contents();
}

/* 位于 SRAM 的入口桩。它必须清除 MSPLIM 并切换到专用应急栈：
   在 MSPLIM 已启用时（见 main），栈溢出故障会在处理程序自身
   压栈时再次出错 -> 递归下降 -> 锁死且没有任何报告。 */
uint32_t        crash_stack[64] __attribute__((aligned(8)));
uint32_t *const crash_stack_top = &crash_stack[64];

void __attribute__((naked)) __not_in_flash_func(isr_hardfault)(void)
{
  __asm volatile(
    "movs r1, #0      \n"
    "msr  MSPLIM, r1  \n"
    "mrs  r0, msp     \n" /* 出错时的帧指针（可能是垃圾值）  */
    "ldr  r2, =crash_stack_top \n"
    "ldr  r2, [r2]    \n"
    "mov  sp, r2      \n" /* 应急栈：压栈不会再触发故障      */
    "ldr  r2, =hardfault_c \n"
    "bx   r2          \n");
}

static bool radio_absent; /* 通用构建：未找到无线芯片——蓝牙禁用 */
/* 插在普通 Pico 2（无 CYW43）上时：USB 音频会枚举、控制台可用，
   但完全没有蓝牙。暴露该状态，Web UI 可以据此提示，而不是显示
   一个永远连不上任何设备的适配器。 */
bool radio_is_absent(void)
{
  return radio_absent;
}

int main()
{

  /* 第一步：解除此前路径留下的、仍在运行的看门狗。
     PICOBOOT REBOOT2（Web 刷机更新）通过短周期看门狗重启——
     在微雪板上它会在复位后继续保持启用，并在启动完成前反复
     触发："Web 更新后启动循环，手动复位后正常"。上电/手动复位
     会清除它，这一行让每次启动都等价。 */
  hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);

  /* crt0 会把 MSPLIM 清零——所以旧的 4 KB 栈在 BT IRQ 中执行
     FDK 解码时会静默溢出（或致命：AAC 停泊导致的 HardFault）。
     现在栈为 24 KB，位于 RAM 顶部（memmap_bigstack.ld）；启用
     硬件栈上限，让今后任何溢出都大声报错。 */
  extern char __StackBottom;
  __asm volatile("msr msplim, %0" ::"r"(&__StackBottom));

  vreg_set_voltage(VREG_VOLTAGE_1_20);
  sleep_ms(100);
  set_sys_clock_khz(250000, true);

  /* 早期同步 UART 控制台（GPIO 0/1 @ 115200）——在没有 SWD 的
     板子（微雪）上，这是观察 USB 启动前死亡过程的唯一窗口。
     从这里开始它采用阻塞打印；一旦非阻塞 USB 控制台就绪，我们
     就把它摘掉（诊断打印污染的教训），之后由运行时 UART 镜像
     按 USBSET_UART 设置接管。它在系统时钟切换之后初始化，
     这样波特率分频是按最终的 250 MHz 时钟计算的。 */
  safe_yank_init(); /* 为按键轮询的 XIP 恢复准备 boot2 的 RAM 副本 */
  stdio_uart_init();
  printf("\n[boot] early UART console up\n");

  // stdio：仅 USB CDC（usb_serial.c 环形缓冲，非阻塞，微秒级）。
  // UART stdio 已从 printf 路径中移除：在 115200 下每个字符阻塞约
  // 87us，一条统计信息就会让整个 BT/音频上下文（与无线传输共享
  // core 0）停顿约 10-25 ms——表现为只要打印东西，耳机里就有随机
  // 爆音（ESP32 "诊断打印污染" 的教训，Pico 版）。如果哪天需要
  // 在 USB 失效时调试，可以恢复 stdout_uart_init() 重新启用。
  stdio_init_all();

  /* 启动阶段的打印会在 CDC 重连窗口丢失（每个 -bk 启动日志都从
     "init ctw43." 开始）——所以也把报告暂存到全局变量，并在
     'R' 调试转储中重新打印，那里才真正读得到。 */
  if (watchdog_caused_reboot())
  {
    if (watchdog_hw->scratch[0] == CRASH_MARK_HARDFAULT)
    {
      last_reset_kind = 2;
      last_fault_pc   = watchdog_hw->scratch[1];
      last_fault_lr   = watchdog_hw->scratch[2];
      last_fault_cfsr = watchdog_hw->scratch[4];
      printf("!!! last reset: HARD FAULT at PC=0x%08lx LR=0x%08lx CORE %lu CFSR=0x%07lx (addr2line -e build-universal/USBPods_Pico2W.elf)\n",
             (unsigned long)last_fault_pc,
             (unsigned long)last_fault_lr,
             (unsigned long)(last_fault_cfsr >> 28),
             (unsigned long)(last_fault_cfsr & 0x0FFFFFFFu));
    }
    else if (watchdog_hw->scratch[0] == CRASH_MARK_PANIC)
    {
      last_reset_kind = 3;
      last_fault_pc   = watchdog_hw->scratch[1]; /* panic 调用者 */
      last_fault_lr   = watchdog_hw->scratch[2]; /* 格式字符串（flash） */
      last_fault_cfsr = watchdog_hw->scratch[4]; /* 第一个可变参数 */
      const char *pm  = (const char *)(uintptr_t)last_fault_lr;
      if (last_fault_lr < 0x10000000u || last_fault_lr >= 0x10400000u)
        pm = "(fmt not in flash)";
      printf("!!! last reset: PANIC from 0x%08lx arg0=0x%lx: \"%s\" (addr2line the from-address)\n",
             (unsigned long)last_fault_pc,
             (unsigned long)last_fault_cfsr,
             pm);
    }
    else
    {
      last_reset_kind = 1;
      last_hang_phase = (uint8_t)watchdog_hw->scratch[6];
      last_hang_irq   = (uint8_t)watchdog_hw->scratch[7];
      last_hang_ticks = watchdog_hw->scratch[3];
      printf("!!! last reset: WATCHDOG (loop starved >2s, phase %u, irq 0x%02x, "
             "usb_irq_ticks %lu — ~4000: IRQs alive/thread stuck; ~0: all IRQs dead)\n",
             last_hang_phase,
             last_hang_irq,
             (unsigned long)last_hang_ticks);
    }
  }
  else
  {
    watchdog_hw->scratch[5] = 0; /* 上电/刷机：重新开始无线探测链 */
  }
  watchdog_hw->scratch[0] = 0;
  watchdog_hw->scratch[1] = 0;
  watchdog_hw->scratch[2] = 0;
  watchdog_hw->scratch[4] = 0;

  flash_safe_execute_core_init();

  settings_init(); /* 日志式存储：加载或迁移旧版页面 */

  { /* 设备绑定授权：校验 blob 与实时硬件 ID（有 blob 时约 100 ms，
       否则立即完成）。绝不把结果持久化为 bool。 */
    extern void license_init(void);
    extern void license_unbind_boot_check(bool);
    license_init();
    /* 解绑握手：真正的断电重启（重新插拔）才能确认一次待解绑。
       我们的软重启会让 watchdog_caused_reboot() 为 true，因此脚本
       无法通过重启设备来伪造重新插拔。 */
    license_unbind_boot_check(!watchdog_caused_reboot());
  }

  uint8_t currect_slot = read_uint8_last_flash();

  printf("init slot is %d\n", currect_slot);

  if (currect_slot != 0x1 && currect_slot != 0x2)
  {
    printf("Doesn't has slot, set the slot to 1\n");
    write_uint8_last_flash(0x1);
    currect_slot = read_uint8_last_flash();
  }

  /* USB 配置顺序必须在 USB 协议栈启动之前锁定。 */
  extern void usb_desc_set_uac1_first(bool on);
  usb_desc_set_uac1_first((read_settings_byte() & USBSET_UAC1) != 0);
  /* 连接模式 2 启动时不暴露音频功能——此时还不可能有耳机连接，
     这样可以避免枚举后立即重新插拔。 */
  extern void usb_desc_set_audio_exposed(bool on);
  usb_desc_set_audio_exposed(settings()->connmode != 2);

  tinyusb_main();
  usb_serial_init(); /* printf 也输出到 USB CDC */
  /* 从这里就开始服务 USB，而不是等无线探测之后。tusb_init() 只是
     初始化协议栈；在 tud_task 运行之前不会枚举，而 usb_serial_task
     （非阻塞 UART 镜像）也挂在同一个定时器上。探测位于两者之间，
     所以在没有 CYW43 的板子上，USB 得不到服务、控制台也无法排空：
     普通 Pico 2（非 W）完全枚举不出来，日志停在 "init slot is 1"，
     之后的打印全卡在环形缓冲里。先启动 USB 意味着无论无线探测
     结果如何，USB 和控制台都能存活。 */
  static repeating_timer_t usb_timer;
  add_repeating_timer_us(-500, usb_timer_callback, NULL, &usb_timer);
  stdio_set_driver_enabled(&stdio_uart, false); /* 关闭阻塞式早期控制台：
                                                   从这里开始由非阻塞镜像
                                                   接管 UART（早期启动打印
                                                   仍留在 UART 上） */
  printf("[boot] switched to USB console + UART mirror\n");
  qmi_regs_dump(); /* 启动时的 flash 模式——与 'r' 报告中的实时值对比 */
  {                /* 一次性读取 JEDEC ID：这块板子用的是哪颗 flash 芯片？
                      （9Fh：厂商、存储类型、容量）。用于判断芯片是否支持
                      Quad，以及它采用谁的 QE 位约定。 */
    uint8_t tx[4] = {0x9F, 0, 0, 0}, rx[4] = {0};
    flash_do_cmd(tx, rx, 4);
    printf("[flash] JEDEC %02x %02x %02x\n", rx[1], rx[2], rx[3]);

    /* 一次性 QE 修复（微雪板慢的根因）：它的 Puya P25Q128（厂商 0x85）
       出厂时 Quad Enable 位未编程，导致启动路径的 Quad 设置失败，
       ROM 退回到带命令前缀的 Dual 0xBB——每次 XIP 未命中约慢 4 倍，
       而中继解码器约 4500 万次未命中的抖动会把它放大到 130 ms/帧
       （Pico 的 Winbond 出厂 QE=1：Quad 0xEB，没有这个问题）。
       QE 位于非易失性 SR2 的第 1 位：设置一次（保存在芯片中），
       然后重启，让 Quad 探测成功。仅在 QE 位确实为 0 时执行——
       每颗芯片一生只重启一次。 */
    if (rx[1] == 0x85)
    {
      uint8_t sr2_tx[2] = {0x35, 0}, sr2_rx[2] = {0};
      flash_do_cmd(sr2_tx, sr2_rx, 2);
      printf("[flash] Puya SR2=0x%02x (QE=%d)\n", sr2_rx[1], (sr2_rx[1] >> 1) & 1);
      if (!(sr2_rx[1] & 0x02))
      {
        uint8_t wren[1]  = {0x06}, wren_rx[1];
        uint8_t wrsr2[2] = {0x31, (uint8_t)(sr2_rx[1] | 0x02)}, wrsr2_rx[2];
        flash_do_cmd(wren, wren_rx, 1);
        flash_do_cmd(wrsr2, wrsr2_rx, 2);
        for (int t = 0; t < 200; t++)
        { /* 轮询 WIP 位，最多 200 ms */
          uint8_t sr1_tx[2] = {0x05, 0}, sr1_rx[2] = {0};
          flash_do_cmd(sr1_tx, sr1_rx, 2);
          if (!(sr1_rx[1] & 0x01))
            break;
          busy_wait_ms(1);
        }
        flash_do_cmd(sr2_tx, sr2_rx, 2);
        printf("[flash] QE programmed, SR2 now 0x%02x — rebooting into quad mode\n",
               sr2_rx[1]);
        if (sr2_rx[1] & 0x02)
        {
          busy_wait_ms(50); /* 让打印刷出去 */
          watchdog_reboot(0, 0, 100);
          while (1)
          {
            tight_loop_contents();
          }
        }
      }
    }
  }
  printf("usbpods fw %s (code %u, build %s %s)\n",
         USBPODS_VERSION_NAME,
         (unsigned)USBPODS_VERSION_CODE,
         __DATE__,
         __TIME__);

  audio_slot_queue_init();

  printf("init ctw43.\n");

#if defined(CYW43_PIN_WL_DYNAMIC) && CYW43_PIN_WL_DYNAMIC
  /* 通用无线启动：每次启动只调用一次 cyw43_arch_init（与已验证的
     分板固件完全相同的代码路径——同一次启动内 deinit/re-init 探测
     会陷入启动循环）。缓存的 board_type 决定引脚组；如果存活测试
     失败（arch init 是惰性的——只有 LED 写入内部的 cyw43_ensure_up
     才真正与芯片通信），就翻转缓存并重启到另一种板型。
     watchdog scratch[5] 统计探测尝试次数（跨复位保留，断电清除）：
     两组都失败后，在无蓝牙的情况下继续运行，让 USB/控制台保持
     存活，而不是无限循环。 */
  {
    static const uint wl_pinsets[2][CYW43_PIN_INDEX_WL_COUNT] = {
      /* REG_ON、DATA_OUT、DATA_IN、HOST_WAKE、CLOCK、CS */
      {23, 24, 24, 24, 29, 25}, /* 1：Raspberry Pi Pico (2) W */
      {36, 37, 37, 37, 39, 38}, /* 2：微雪 RP2350B-Plus-W */
    };
    static const char *wl_names[2] = {"Pico 2 W", "Waveshare RP2350B-Plus-W"};
    /* scratch[5] = 上电以来尝试过的板型位掩码（bit0 pico，bit1
       waveshare）——重启翻转状态放在这里，而不是 settings，这样
       设置提交失败也不会卡住探测链（硬件现象：翻转从未持久化 ->
       每次启动都用同一组错误引脚，而过期的计数器会完全跳过
       第二种板型）。 */
    uint32_t tried = watchdog_hw->scratch[5] & 0x3;
    int      idx   = -1;
    if (tried == 0)
      idx = (settings()->board_type == 2) ? 1 : 0;
    else if (tried == 1)
      idx = 1; /* 已试 Pico -> 下一个试微雪 */
    else if (tried == 2)
      idx = 0; /* 已试微雪 -> 下一个试 Pico */
    if (idx >= 0)
    {
      cyw43_set_pins_wl((uint *)wl_pinsets[idx]);
      printf("radio: trying %s pins (tried-mask 0x%lx)\n",
             wl_names[idx],
             (unsigned long)tried);
      bool radio_up = (cyw43_arch_init() == 0) && (cyw43_gpio_set(&cyw43_state, CYW43_WL_GPIO_LED_PIN, true) == 0);
      if (radio_up)
      {
        printf("radio UP: %s\n", wl_names[idx]);
        watchdog_hw->scratch[5] = 0;
        if (settings()->board_type != idx + 1)
        {
          settings()->board_type = (uint8_t)(idx + 1);
          settings_mark_dirty(); /* 为后续启动保留快速路径 */
        }
        /* 不再降低微雪板的 QSPI 速度：卡死的原因是 CS 拉低破坏了
           连续读模式（现在 get_bootsel_button 通过 boot2 重入自愈），
           而不是 flash 速度余量。clkdiv 4 只是为那个错误理论买的
           保险——它反而让 FDK AAC-LC 中继解码在 XIP 缓存上抖动到
           约 150 ms/帧（rpktdrop 696/824，underrun 63："在混音门
           之间只能播放很短时间"）。现在所有板子都像 Pico 一样以
           clkdiv 2 的全速运行。 */
      }
      else
      {
        watchdog_hw->scratch[5] = tried | (1u << idx);
        if ((watchdog_hw->scratch[5] & 0x3) != 0x3)
        {
          printf("radio not on %s pins — rebooting to try %s\n",
                 wl_names[idx],
                 wl_names[1 - idx]);
          watchdog_reboot(0, 0, 100);
          while (1)
          {
            tight_loop_contents();
          }
        }
        printf("radio not found on ANY pin set — Bluetooth DISABLED this boot\n");
        radio_absent = true;
      }
    }
    else
    {
      printf("radio not found on ANY pin set — Bluetooth DISABLED this boot\n");
      printf("*** This board has NO wireless. USB audio and the console work,\n");
      printf("*** but there is no Bluetooth — USBPods needs a Pico 2 W.\n");
      radio_absent = true;
    }
  }
#else
  // 初始化 CYW43 驱动
  if (cyw43_arch_init())
  {
    printf("cyw43_arch_init() failed.\n");
    return -1;
  }
#endif

  if (!radio_absent)
  {
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 1);
    btstack_main(0, NULL);
    if (read_settings_byte() & USBSET_GAME)
    { /* 恢复游戏模式 */
      extern void aap_set_game(bool on);
      aap_set_game(true);
    }
  }
  sleep_ms(200);

  // 注意：FDK-AAC 在 Core 1 上会挂起（可能是内部全局状态 / malloc
  // 竞争）。目前编码仍放在 Core 0。
  // multicore_launch_core1_with_stack(core1_aaceld_encoder_loop, core1_stack, sizeof(core1_stack));

  static repeating_timer_t bootsel_timer;
  /* 现在所有板子上的按键轮询都是安全的——get_bootsel_button 每次
     拉低 CS 后都会通过 boot2 重新进入 XIP（见上方 SAFE-YANK）。 */
  add_repeating_timer_us(20000, bootsel_timer_callback, NULL, &bootsel_timer);

  // 启用看门狗——主循环停止喂狗就自动复位（2 秒）
  watchdog_enable(2000, true);

  uint16_t boot_ticks  = 0;
  bool     boot_dialed = false;
  while (1)
  {
    /* scratch[6] = 看门狗触发时主循环死在哪一步
       （1 USB、2 设置、3 中继解码、4 ELD 重建、5 尾部）——
       由复位横幅打印出来。 */
    watchdog_update();           // 喂狗
    watchdog_hw->scratch[3] = 0; /* 重置 USB IRQ 存活窗口 */
    watchdog_hw->scratch[6] = 1;
    tinyusb_control_task();
    watchdog_hw->scratch[6] = 2;
    settings_tick(); // 防抖后的 flash 提交（仅主循环）
    {
      extern void license_task(void);
      license_task();
    } // 延迟重新校验
    watchdog_hw->scratch[6] = 3;
    /* 中继 AAC 解码（每个包 2-4 ms 的 FDK 工作放在这里，而不是
       无线 IRQ 中）。有界排空：在射频竞争下（双流播放时同时拨号），
       数据包到达速度可能和我们解码一样快——旧的"全部排空"循环
       因此永远退不出去，饿死看门狗（两块板都出现"bt sink 开始
       播放后崩溃"）。每 50 ms 处理 6 个包（约 140 ms 音频）仍然
       能很快追上；超过 8 槽环形缓冲的溢出会退化为计数的丢弃，
       而不是重启。 */
    /* 这两项都会访问 BTstack/编码器状态，而这些状态只在无线
       启动后才存在。在没有 CYW43 的板子（普通 Pico 2）上，这些
       状态从未初始化，主循环会死在这里——阶段 3，所有 IRQ 都已
       死亡，USB 从未枚举，控制台镜像也在启动中途停止。跳过它们，
       板子就能作为一个没有蓝牙的 USB 设备继续运行，UI 现在
       就是这样提示的。 */
    if (!radio_absent)
    {
      for (int rn = 0; rn < 6 && bt_sink_relay_work(); rn++)
      {
      }
      watchdog_hw->scratch[6] = 4;
      a2dp_source_main_work(); /* 延迟执行 ELD 编码器重建（TX 停顿时） */
    }
    else
    {
      /* console_init()（以及按键处理程序）是在 btstack_main() 内部
         注册的，而没有无线的板子根本不会运行 btstack_main()。
         btstack_stdin_setup() 需要 run loop，所以这里改为轮询 stdin：
         否则，恰恰是在你要诊断问题的那块板子上，控制台是哑的。 */
      extern void console_key(char cmd);
      int         ch;
      while ((ch = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT)
        console_key((char)ch);
    }
    watchdog_hw->scratch[6] = 5;
    /* 上电自动回连（USB 设置位）：启动几秒后、BTstack 稳定下来，
       尝试拨号一次。 */
    if (!boot_dialed && ++boot_ticks == 60)
    { /* 约 3 秒 */
      boot_dialed = true;
      if (!radio_absent && (read_settings_byte() & USBSET_BOOTCONN) && !get_a2dp_connected_flag())
      {
        printf("auto-connect at power-on\n");
        a2dp_source_reconnect();
      }
    }
    watchdog_hw->scratch[6] = 6; /* 6 = 位于主循环等待中 */
    /* sleep_ms 本身没问题（"卡死的 sleep" 是 CS 拉低自旋）。
       中继模式下的节奏很重要：吞吐 = 排空上限 /（解码时间 + sleep）。
       AAC-LC 解码实际约 18 ms/包（dec_us 平均 17935，最大 43 ms）——
       sleep 50 时是 6/(108+50) ≈ 38 包/秒，低于手机的约 43 包/秒
       （硬件现象：rpktdrop 14%、underrun、Pico 上混音门循环——
       "aac-lc 不再稳定"）。中继时 sleep 10：6/(108+10) ≈ 51 包/秒，
       留有余量。之前改回固定 50 ms 用的是忽略解码时间的上限计算——
       那是错的。 */
    sleep_ms(bt_sink_relay_streaming() ? 10 : 50);
  }
}
