#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

bool upload_queue_enabled(void);
bool upload_queue_start(void);
bool upload_queue_add(const char *wav, time_t recorded_at, uint32_t seconds);
bool upload_queue_busy(void);

void upload_queue_pause(void);
void upload_queue_play(void);
void upload_queue_setup(bool active);
