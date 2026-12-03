// UART link to the S3 (protocol: logic/chip_link.h). See link.c.
#pragma once
#include <stdint.h>

#include "logic/chip_link.h"

// Starts UART1 and the link task.
void link_start(void);
// Frames to the S3 (safe from any task, after link_start): a device record ('d' found / 'i' current speaker),
// the current speaker ('i', from bt_info), and the end of a scan ('n').
void link_send_device(uint8_t type, const chip_link_device_t *d);
void link_send_info(void);
void link_send_scan_done(uint32_t count);
