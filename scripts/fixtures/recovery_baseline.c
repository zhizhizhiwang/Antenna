#include "antenna_host.h"

static int invoke(const char *operation, const antenna_buffer_t *inputs, size_t count)
{
    (void)operation;
    (void)inputs;
    (void)count;
    return antenna_return_json("{\"healthy\":true}");
}

int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const antenna_module_t app = {
        .abi_version = ANTENNA_ABI_VERSION,
        .struct_size = sizeof(app),
        .manifest_json = "{\"operations\":[{\"name\":\"ping\","
            "\"input_schema\":{\"type\":\"object\"},\"output_schema\":{\"type\":\"object\"}}],\"channels\":[]}",
        .invoke = invoke,
    };
    return antenna_register(&app);
}
