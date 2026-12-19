#pragma once
#include "esp_err.h"

// Historical API name retained; internally GPIO60 (+/previous) and GPIO61
// (-/next) are independent active-low, debounced strapping-pin inputs.
// GPIO61 >=400ms preserves the original wake/unlock/screen-action menu.
esp_err_t gpio0_service_init(void);
void gpio0_service_update(void);
void gpio0_service_suspend(void);
