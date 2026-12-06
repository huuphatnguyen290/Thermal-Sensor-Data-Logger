#pragma once

#include <cstdint>

#include "driver/gptimer.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace thermolog::fw {

// Hardware periodic timer that wakes the acquisition task once per period.
//
// The alarm auto-reloads in hardware, so wake-ups stay on a fixed grid and
// do not accumulate the drift of a delay()-based loop. The ISR only sends a
// task notification; the task reads the monotonic clock itself and the
// shared DeadlineScheduler decides which slot is due (and reports any slot
// that was missed as a gap).
class AcquisitionTimer {
public:
    esp_err_t start(TaskHandle_t task, std::uint32_t period_us);
    void stop();

    // Wake-ups delivered by the ISR (diagnostics).
    std::uint32_t alarms() const { return alarms_; }

private:
    static bool on_alarm(gptimer_handle_t timer, const gptimer_alarm_event_data_t* event,
                         void* context);

    gptimer_handle_t timer_ = nullptr;
    TaskHandle_t task_ = nullptr;
    volatile std::uint32_t alarms_ = 0;
};

}  // namespace thermolog::fw
