#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "antenna_host.h"
#include "usb/usb_host.h"

static usb_host_client_handle_t client;
static usb_device_handle_t camera;
static bool installed;
static uint8_t address;

static void usb_event(const usb_host_client_event_msg_t *event, void *context)
{
    (void)context;
    if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV && !camera) {
        if (usb_host_device_open(client, event->new_dev.address, &camera) == ESP_OK)
            address = event->new_dev.address;
    } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE && camera == event->dev_gone.dev_hdl) {
        usb_host_device_close(client, camera);
        camera = NULL;
    }
}

static void tick(uint32_t now)
{
    (void)now;
    uint32_t events;
    usb_host_lib_handle_events(0, &events);
    usb_host_client_handle_events(client, 0);
}

static int stop(void)
{
    if (camera && usb_host_device_close(client, camera) != ESP_OK) return -1;
    camera = NULL;
    if (client && usb_host_client_deregister(client) != ESP_OK) return -1;
    client = NULL;
    if (!installed) return 0;
    esp_err_t err = usb_host_device_free_all();
    if (err == ESP_ERR_NOT_FINISHED) {
        uint32_t flags = 0;
        for (int n = 0; n < 80 && !(flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE); ++n) {
            uint32_t next = 0;
            usb_host_lib_handle_events(pdMS_TO_TICKS(10), &next);
            flags |= next;
        }
        if (!(flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE)) return -1;
    } else if (err != ESP_OK) {
        return -1;
    }
    if (usb_host_uninstall() != ESP_OK) return -1;
    installed = false;
    return 0;
}

static int inspect(const char *operation, const antenna_buffer_t *inputs, size_t count)
{
    (void)inputs;
    if (strcmp(operation, "read_descriptors") || count) return antenna_fail("Expected read_descriptors");
    if (!camera) return antenna_fail("No enumerated USB device on the S3 host port");
    const usb_device_desc_t *device;
    const usb_config_desc_t *config;
    if (usb_host_get_device_descriptor(camera, &device) != ESP_OK ||
        usb_host_get_active_config_descriptor(camera, &config) != ESP_OK)
        return antenna_fail("USB descriptor read failed");
    if (antenna_output("application/octet-stream", config, config->wTotalLength))
        return antenna_fail("Could not return the active configuration descriptor");
    char result[160];
    snprintf(result, sizeof result,
             "{\"address\":%u,\"vid\":%u,\"pid\":%u,\"interfaces\":%u,\"configuration_bytes\":%u}",
             (unsigned)address, (unsigned)device->idVendor, (unsigned)device->idProduct,
             (unsigned)config->bNumInterfaces, (unsigned)config->wTotalLength);
    return antenna_return_json(result);
}

int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const usb_host_config_t host = {.intr_flags = ESP_INTR_FLAG_LEVEL1};
    if (usb_host_install(&host) != ESP_OK) return -1;
    installed = true;
    const usb_host_client_config_t config = {
        .is_synchronous = false, .max_num_event_msg = 5, .async = {.client_event_callback = usb_event}
    };
    int rc = usb_host_client_register(&config, &client);
    static const char manifest[] =
        "{\"operations\":[{\"name\":\"read_descriptors\",\"description\":\"Read USB descriptors on the S3 host\","
        "\"input_schema\":{\"type\":\"object\",\"additionalProperties\":false},"
        "\"output_schema\":{\"type\":\"object\"}}],\"channels\":[]}";
    const antenna_module_t module = {
        .abi_version = ANTENNA_ABI_VERSION, .struct_size = sizeof module, .manifest_json = manifest,
        .invoke = inspect, .tick = tick, .stop = stop
    };
    if (!rc) rc = antenna_register(&module);
    if (rc) stop();
    return rc;
}
