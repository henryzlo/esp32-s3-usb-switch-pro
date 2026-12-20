#include "ble.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define DEVICE_NAME "Liminal Switch"
#define STATE_VERSION 1
#define STATE_LENGTH 13
#define VALID_BUTTONS 0x3ffffu
#define INPUT_TIMEOUT_US 350000

// UUIDs are in Bluetooth wire order, least significant byte first.
#define LIMINAL_UUID(id) BLE_UUID128_INIT(0x9b, 0xd2, 0x81, 0xab, 0x74, 0x51, \
                                          0xfa, 0xaa, 0x98, 0x4d, 0x5d, 0xa6, \
                                          id, 0xe4, 0x7f, 0x39)
static const ble_uuid128_t service_uuid = LIMINAL_UUID(0x01);
static const ble_uuid128_t input_uuid = LIMINAL_UUID(0x02);
static const ble_uuid128_t status_uuid = LIMINAL_UUID(0x03);
static const char *TAG = "liminal_ble";

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static controller_state_t latest;
static int64_t deadline;
static uint8_t address_type;

static void clear_input(void) {
    portENTER_CRITICAL(&state_lock);
    latest = (controller_state_t){0};
    deadline = 0;
    portEXIT_CRITICAL(&state_lock);
}

controller_state_t controller_ble_state(void) {
    controller_state_t state = {0};
    portENTER_CRITICAL(&state_lock);
    if (esp_timer_get_time() < deadline) {
        state = latest;
    }
    portEXIT_CRITICAL(&state_lock);
    return state;
}

static int write_input(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctx, void *arg) {
    uint8_t packet[STATE_LENGTH];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctx->om, packet, sizeof(packet), &length) || length != sizeof(packet)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (packet[0] != STATE_VERSION) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    controller_state_t state = {0};
    for (unsigned i = 0; i < 4; ++i) {
        state.buttons |= (uint32_t)packet[1 + i] << (8 * i);
        unsigned offset = 5 + 2 * i;
        state.axes[i] = (int16_t)(packet[offset] | (packet[offset + 1] << 8));
        if (state.axes[i] == INT16_MIN) {
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
    }
    if (state.buttons & ~VALID_BUTTONS) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    // Opposite D-pad directions cancel one another.
    if ((state.buttons & 0xc000) == 0xc000) {
        state.buttons &= ~0xc000u;
    }
    if ((state.buttons & 0x30000) == 0x30000) {
        state.buttons &= ~0x30000u;
    }

    portENTER_CRITICAL(&state_lock);
    latest = state;
    deadline = esp_timer_get_time() + INPUT_TIMEOUT_US;
    portEXIT_CRITICAL(&state_lock);
    return 0;
}

static int read_status(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctx, void *arg) {
    controller_state_t state = controller_ble_state();
    uint8_t status[STATE_LENGTH + 1] = {STATE_VERSION};
    for (unsigned i = 0; i < 4; ++i) {
        status[1 + i] = state.buttons >> (8 * i);
        uint16_t axis = (uint16_t)state.axes[i];
        status[5 + 2 * i] = axis & 0xff;
        status[6 + 2 * i] = axis >> 8;
    }
    status[STATE_LENGTH] = controller_usb_ready();
    return os_mbuf_append(ctx->om, status, sizeof(status)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

static const struct ble_gatt_chr_def characteristics[] = {
    {.uuid = &input_uuid.u, .access_cb = write_input, .flags = BLE_GATT_CHR_F_WRITE},
    {.uuid = &status_uuid.u, .access_cb = read_status, .flags = BLE_GATT_CHR_F_READ},
    {0},
};

static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &service_uuid.u, .characteristics = characteristics},
    {0},
};

static void advertise(void);

static int gap_event(struct ble_gap_event *event, void *arg) {
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        clear_input();
        if (event->connect.status) {
            advertise();
        } else {
            ESP_LOGI(TAG, "Mac connected");
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        clear_input();
        ESP_LOGI(TAG, "BLE disconnected");
        advertise();
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void) {
    struct ble_hs_adv_fields ad = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .uuids128 = &service_uuid,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    struct ble_hs_adv_fields scan = {
        .name = (const uint8_t *)DEVICE_NAME,
        .name_len = sizeof(DEVICE_NAME) - 1,
        .name_is_complete = 1,
    };
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    int rc = ble_gap_adv_set_fields(&ad);
    if (!rc) {
        rc = ble_gap_adv_rsp_set_fields(&scan);
    }
    if (!rc) {
        rc = ble_gap_adv_start(address_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc) {
        ESP_LOGE(TAG, "Advertising failed (%d)", rc);
    } else {
        ESP_LOGI(TAG, "Advertising as %s", DEVICE_NAME);
    }
}

static void on_sync(void) {
    int rc = ble_hs_id_infer_auto(0, &address_type);
    if (rc) {
        ESP_LOGE(TAG, "Could not obtain a BLE address (%d)", rc);
        return;
    }
    advertise();
}

static void on_reset(int reason) {
    clear_input();
    ESP_LOGW(TAG, "BLE stack reset (%d)", reason);
}

static void host_task(void *arg) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t controller_ble_start(void) {
    esp_err_t result = nimble_port_init();
    if (result != ESP_OK) {
        return result;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(DEVICE_NAME) ||
        ble_gatts_count_cfg(services) || ble_gatts_add_svcs(services)) {
        return ESP_FAIL;
    }
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}
