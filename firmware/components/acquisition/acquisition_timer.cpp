#include "acquisition_timer.hpp"

#include "esp_attr.h"
#include "esp_check.h"

namespace thermolog::fw {

namespace {
constexpr const char* kTag = "acq_timer";
}

bool IRAM_ATTR AcquisitionTimer::on_alarm(gptimer_handle_t /*timer*/,
                                          const gptimer_alarm_event_data_t* /*event*/,
                                          void* context) {
    // Keep this short: no logging, allocation, I/O or blocking calls.
    auto* self = static_cast<AcquisitionTimer*>(context);
    self->alarms_ = self->alarms_ + 1;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(self->task_, &woken);
    return woken == pdTRUE;
}

esp_err_t AcquisitionTimer::start(TaskHandle_t task, std::uint32_t period_us) {
    task_ = task;
    gptimer_config_t config = {};
    config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
    config.direction = GPTIMER_COUNT_UP;
    config.resolution_hz = 1'000'000;  // 1 tick = 1 us
    ESP_RETURN_ON_ERROR(gptimer_new_timer(&config, &timer_), kTag, "new timer");

    gptimer_event_callbacks_t callbacks = {};
    callbacks.on_alarm = &AcquisitionTimer::on_alarm;
    ESP_RETURN_ON_ERROR(gptimer_register_event_callbacks(timer_, &callbacks, this), kTag,
                        "callbacks");

    gptimer_alarm_config_t alarm = {};
    alarm.alarm_count = period_us;
    alarm.reload_count = 0;
    alarm.flags.auto_reload_on_alarm = true;
    ESP_RETURN_ON_ERROR(gptimer_set_alarm_action(timer_, &alarm), kTag, "alarm");
    ESP_RETURN_ON_ERROR(gptimer_enable(timer_), kTag, "enable");
    return gptimer_start(timer_);
}

void AcquisitionTimer::stop() {
    if (timer_ != nullptr) {
        gptimer_stop(timer_);
        gptimer_disable(timer_);
        gptimer_del_timer(timer_);
        timer_ = nullptr;
    }
}

}  // namespace thermolog::fw
