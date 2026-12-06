#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* All protocol callbacks execute on the application worker. */
void device_protocol_init(void);
void device_protocol_online(void);
void device_protocol_offline(void);
void device_protocol_receive(bool binary, const uint8_t *data, size_t len);
void device_protocol_tick(void);
void relay_worker_start(void);
uint32_t station_start_uptime_ms(void);
uint32_t relay_first_connect_uptime_ms(void);
void relay_transport_start(void);
bool relay_send(bool binary, const void *data, size_t len);
void relay_disconnect(void);
