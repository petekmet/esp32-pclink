#include "status.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static status_t s_status = {.pos = STATUS_NO_POS};

void status_report(const char *dev, int unit, const char *op, const char *file, uint32_t pos, uint32_t len,
                   int err)
{
    status_t s;
    snprintf(s.dev, sizeof(s.dev), "%s%d", dev, unit);
    strlcpy(s.op, op, sizeof(s.op));
    if (file)
        strlcpy(s.file, file, sizeof(s.file));
    s.pos = pos;
    s.len = len;
    s.err = err;

    taskENTER_CRITICAL(&s_mux);
    if (!file)
        memcpy(s.file, s_status.file, sizeof(s.file));
    s.seq = s_status.seq + 1;
    s_status = s;
    taskEXIT_CRITICAL(&s_mux);
}

void status_get(status_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_status;
    taskEXIT_CRITICAL(&s_mux);
}
