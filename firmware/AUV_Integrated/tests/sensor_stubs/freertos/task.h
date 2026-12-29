#pragma once
#include "FreeRTOS.h"
inline int xTaskCreatePinnedToCore(void (*)(void *), const char *, unsigned,
    void *, unsigned, void *, unsigned) { ++FakeSensor::taskCreates; return pdPASS; }
inline void vTaskDelay(unsigned) {}
