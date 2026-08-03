#ifndef PINEVOICE_REALTIME_VA_CLIENT_H_
#define PINEVOICE_REALTIME_VA_CLIENT_H_

#include <stdbool.h>
#include <stdint.h>

void va_client_init(void);
void va_client_start_session(void);
void va_client_interrupt(void);
void va_client_send_audio(const uint8_t *data, uint32_t length);
bool va_client_is_connected(void);

#endif
