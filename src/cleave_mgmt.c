/*
 * Copyright (c) 2025
 * SPDX-License-Identifier: MIT
 *
 * CLEAVE HHJP 管理用ポート（左手・central）。
 * snippet cleave-mgmt が追加する専用の USB シリアルポートで、設定ツール
 * （tools/bt-profiles）とやり取りする。ZMK のデバッグログは使わない。
 *
 * キーボード → ツール（1行1件）:
 *   BTPROF|BEGIN|<device name>|<active profile>|<profile count>
 *   BTPROF|FW|<firmware commit (short)>
 *   BTPROF|ID|<own identity address>
 *   BTPROF|P|<index>|<active 0/1>|<bonded 0/1>|<connected 0/1>|<peer address>
 *   BTPROF|B|<bonded address>|<profile index or -1>
 *   BTPROF|LAYER|<highest active layer index>|<layer state bitmask (hex)>
 *   BTPROF|END
 *   BTPROF|ACK|<command>|<result>
 *
 * ツール → キーボード:
 *   BTCMD dump | BTCMD clear <index> | BTCMD clearall | BTCMD disc <index>
 *   BTCMD boot（左手を UF2 書き込みモードで再起動）| BTCMD reset
 *
 * ポートが開かれている間（DTR オン）だけ、定期的に状態を送る。
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/addr.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <dt-bindings/zmk/reset.h>

#include <zmk/ble.h>
#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/layer_state_changed.h>

#ifndef CLEAVE_FW_SHA
#define CLEAVE_FW_SHA "unknown"
#endif

static const struct device *mgmt = DEVICE_DT_GET(DT_CHOSEN(cleave_mgmt_uart));

/* 送信はすべてシステムワークキューから行うので、排他は不要 */
static void out(const char *fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintk(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n >= (int)sizeof(buf)) {
        n = sizeof(buf) - 1;
    }
    for (int i = 0; i < n; i++) {
        uart_poll_out(mgmt, buf[i]);
    }
}

static bool port_open(void) {
    uint32_t dtr = 0;
    if (uart_line_ctrl_get(mgmt, UART_LINE_CTRL_DTR, &dtr) != 0) {
        return true;
    }
    return dtr != 0;
}

static void dump_bond(const struct bt_bond_info *info, void *user_data) {
    char a[BT_ADDR_LE_STR_LEN];
    bt_addr_le_to_str(&info->addr, a, sizeof(a));
    int idx = zmk_ble_profile_index(&info->addr);
    out("BTPROF|B|%s|%d\n", a, idx >= 0 && idx < ZMK_BLE_PROFILE_COUNT ? idx : -1);
}

static void print_layer(void) {
    out("BTPROF|LAYER|%d|%x\n", zmk_keymap_highest_layer_active(),
        (unsigned int)zmk_keymap_layer_state());
}

static void dump(void) {
    char a[BT_ADDR_LE_STR_LEN];
    int active = zmk_ble_active_profile_index();

    out("BTPROF|BEGIN|%s|%d|%d\n", CONFIG_BT_DEVICE_NAME, active, ZMK_BLE_PROFILE_COUNT);
    out("BTPROF|FW|%s\n", CLEAVE_FW_SHA);

    bt_addr_le_t ids[CONFIG_BT_ID_MAX];
    size_t count = CONFIG_BT_ID_MAX;
    bt_id_get(ids, &count);
    for (size_t i = 0; i < count; i++) {
        bt_addr_le_to_str(&ids[i], a, sizeof(a));
        out("BTPROF|ID|%s\n", a);
    }

    for (uint8_t i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        bool open = zmk_ble_profile_is_open(i);
        bt_addr_le_to_str(zmk_ble_profile_address(i), a, sizeof(a));
        out("BTPROF|P|%d|%d|%d|%d|%s\n", i, i == active, !open, zmk_ble_profile_is_connected(i),
            open ? "-" : a);
    }

    bt_foreach_bond(BT_ID_DEFAULT, dump_bond, NULL);
    print_layer();
    out("BTPROF|END\n");
}

/* 1秒ごとにポートの状態を見て、開かれた直後と一定間隔で状態を送る */
static bool was_open;
static int64_t last_dump;

static void tick_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, tick_cb);

static void tick_cb(struct k_work *work) {
    bool now_open = port_open();
    int64_t now = k_uptime_get();
    if (now_open && (!was_open || last_dump == 0 ||
                     now - last_dump >= CONFIG_CLEAVE_MGMT_INTERVAL_SEC * 1000)) {
        dump();
        last_dump = now;
    }
    was_open = now_open;
    k_work_schedule(&tick_work, K_SECONDS(1));
}

static void dump_soon(void) {
    last_dump = 0;
    k_work_reschedule(&tick_work, K_MSEC(300));
}

static int profile_changed_cb(const zmk_event_t *eh) {
    dump_soon();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(cleave_mgmt_profile, profile_changed_cb);
ZMK_SUBSCRIPTION(cleave_mgmt_profile, zmk_ble_active_profile_changed);

/* レイヤー切替を設定ツールのレイヤ監視へ通知する */
static void layer_work_cb(struct k_work *work) {
    if (port_open()) {
        print_layer();
    }
}
static K_WORK_DEFINE(layer_work, layer_work_cb);

static int layer_changed_cb(const zmk_event_t *eh) {
    k_work_submit(&layer_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(cleave_mgmt_layer, layer_changed_cb);
ZMK_SUBSCRIPTION(cleave_mgmt_layer, zmk_layer_state_changed);

/* ---- コマンド ---- */
#define CMD_MAX 32
static char rx_buf[CMD_MAX], cmd_buf[CMD_MAX];
static size_t rx_len;

static void clear_profile(uint8_t index) {
    int prev = zmk_ble_active_profile_index();
    if (prev != index) {
        zmk_ble_prof_select(index);
    }
    zmk_ble_clear_bonds();
    if (prev != index) {
        zmk_ble_prof_select(prev);
    }
}

static void cmd_work_cb(struct k_work *work) {
    char *c = cmd_buf;
    int rc = 0;
    if (strncmp(c, "BTCMD ", 6) != 0) {
        return;
    }
    c += 6;
    if (strcmp(c, "dump") == 0) {
        rc = 0;
    } else if (strncmp(c, "clear ", 6) == 0) {
        int i = atoi(c + 6);
        if (i < 0 || i >= ZMK_BLE_PROFILE_COUNT) {
            rc = -ERANGE;
        } else {
            clear_profile((uint8_t)i);
        }
    } else if (strcmp(c, "clearall") == 0) {
        zmk_ble_clear_all_bonds();
    } else if (strncmp(c, "disc ", 5) == 0) {
        int i = atoi(c + 5);
        rc = (i < 0 || i >= ZMK_BLE_PROFILE_COUNT) ? -ERANGE : zmk_ble_prof_disconnect((uint8_t)i);
    } else if (strcmp(c, "boot") == 0 || strcmp(c, "reset") == 0) {
        bool boot = c[0] == 'b';
        out("BTPROF|ACK|%s|0\n", c);
        k_msleep(300); /* ACK を送り切ってから再起動する */
        sys_reboot(boot ? RST_UF2 : RST_COLD);
        return;
    } else {
        rc = -EINVAL;
    }
    out("BTPROF|ACK|%s|%d\n", c, rc);
    dump_soon();
}
static K_WORK_DEFINE(cmd_work, cmd_work_cb);

static void uart_cb(const struct device *dev, void *user_data) {
    uint8_t ch;
    if (!uart_irq_update(dev)) {
        return;
    }
    while (uart_irq_rx_ready(dev) && uart_fifo_read(dev, &ch, 1) == 1) {
        if (ch == '\r' || ch == '\n') {
            if (rx_len > 0 && !k_work_is_pending(&cmd_work)) {
                rx_buf[rx_len] = '\0';
                memcpy(cmd_buf, rx_buf, rx_len + 1);
                k_work_submit(&cmd_work);
            }
            rx_len = 0;
        } else if (rx_len < CMD_MAX - 1) {
            rx_buf[rx_len++] = (char)ch;
        }
    }
}

static int cleave_mgmt_init(void) {
    if (!device_is_ready(mgmt)) {
        return 0;
    }
    uart_irq_callback_user_data_set(mgmt, uart_cb, NULL);
    uart_irq_rx_enable(mgmt);
    k_work_schedule(&tick_work, K_SECONDS(2));
    return 0;
}

SYS_INIT(cleave_mgmt_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
