#include <array>
#include <algorithm>
#include <atomic>
#include <optional>

#include "ble.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "switch_pro.hpp"
#include "usb_device.hpp"

namespace {
constexpr char TAG[] = "liminal_usb";
std::atomic<bool> usb_mounted{false};
std::atomic<bool> usb_ready{false};
std::atomic<uint32_t> usb_session{0};

struct UsbReply {
    uint32_t session;
    uint8_t id;
    uint8_t length;
    std::array<uint8_t, 63> payload;
};

void queue_reply(QueueHandle_t queue, const std::optional<espp::SwitchPro::ReportData> &report) {
    if (!report || report->second.size() > UsbReply{}.payload.size()) {
        return;
    }
    UsbReply reply{usb_session.load(), report->first, static_cast<uint8_t>(report->second.size()), {}};
    std::copy(report->second.begin(), report->second.end(), reply.payload.begin());
    // The TinyUSB task must never wait for its own endpoint.
    if (xQueueSend(queue, &reply, 0) != pdTRUE) {
        ESP_LOGW(TAG, "USB reply queue full");
    }
}

void apply_state(espp::SwitchPro &controller, const controller_state_t &state) {
    const auto pressed = [&](unsigned bit) { return (state.buttons & (1u << bit)) != 0; };
    const auto axis = [&](unsigned i) { return state.axes[i] / 32767.0f; };
    controller.update_input_report([&](espp::SwitchPro::InputReport &report) {
        report.set_button_a(pressed(0));
        report.set_button_b(pressed(1));
        report.set_button_x(pressed(2));
        report.set_button_y(pressed(3));
        report.set_button_l(pressed(4));
        report.set_button_r(pressed(5));
        report.set_button_zl(pressed(6));
        report.set_button_zr(pressed(7));
        report.set_button_minus(pressed(8));
        report.set_button_plus(pressed(9));
        report.set_button_thumb_l(pressed(10));
        report.set_button_thumb_r(pressed(11));
        report.set_button_home(pressed(12));
        report.set_button_capture(pressed(13));
        report.set_dpad(pressed(14), pressed(15), pressed(16), pressed(17));
        report.set_left_joystick(axis(0), axis(1));
        report.set_right_joystick(axis(2), axis(3));
    });
}
} // namespace

extern "C" bool controller_usb_ready(void) {
    return usb_ready.load();
}

extern "C" void app_main(void) {
    ESP_ERROR_CHECK(nvs_flash_init());

    espp::SwitchPro controller({});
    usb_ready = false;
    QueueHandle_t replies = xQueueCreate(16, sizeof(UsbReply));
    ESP_ERROR_CHECK(replies ? ESP_OK : ESP_ERR_NO_MEM);

    espp::UsbDevice::Config config;
    config.vid = espp::SwitchPro::vid;
    config.pid = espp::SwitchPro::pid;
    config.manufacturer = espp::SwitchPro::manufacturer_name;
    config.product = espp::SwitchPro::product_name;
    config.bcd_device = espp::SwitchPro::bcd_device;
    config.max_power_ma = espp::SwitchPro::max_power_ma;
    config.remote_wakeup = espp::SwitchPro::remote_wakeup;

    espp::UsbDevice::HidFunction hid;
    hid.interface_name = "Switch Pro Controller";
    hid.report_descriptor = controller.get_report_descriptor();
    hid.has_out_endpoint = true;
    hid.poll_interval_ms = 8;
    hid.on_receive = [&](std::span<const uint8_t> data) {
        if (!data.empty()) {
            queue_reply(replies, controller.on_hid_report(data.front(), data.data(), data.size()));
        }
    };
    config.hid = std::move(hid);

    espp::UsbDevice usb(config);
    usb.set_mount_callback([&] {
        ++usb_session;
        xQueueReset(replies);
        queue_reply(replies, controller.on_attach());
        usb_mounted = true;
        ESP_LOGI(TAG, "USB host mounted");
    });
    usb.set_unmount_callback([&] {
        usb_mounted = false;
        usb_ready = false;
        ++usb_session;
        xQueueReset(replies);
    });

    std::error_code error;
    if (!usb.initialize(error)) {
        ESP_LOGE(TAG, "USB initialization failed: %s", error.message().c_str());
    }
    ESP_ERROR_CHECK(controller_ble_start());

    // Send replies before periodic state reports. Check the input deadline on
    // every iteration, including while the host is exchanging commands.
    std::optional<UsbReply> pending;
    for (;;) {
        apply_state(controller, controller_ble_state());
        const bool ready = usb_mounted.load() && controller.is_ready();
        if (ready && !usb_ready.exchange(true)) {
            ESP_LOGI(TAG, "USB controller handshake complete");
        } else if (!ready) {
            usb_ready = false;
        }
        if (pending && pending->session != usb_session.load()) {
            pending.reset();
        }
        if (!pending) {
            UsbReply reply;
            if (xQueueReceive(replies, &reply, 0) == pdTRUE) {
                pending = reply;
            }
        }
        if (pending) {
            if (usb.write_hid_report(pending->id, {pending->payload.data(), pending->length})) {
                pending.reset();
            }
        } else if (ready) {
            usb.write_hid_report(controller.input_report_id(), controller.get_input_report());
        }
        vTaskDelay(1);
    }
}
