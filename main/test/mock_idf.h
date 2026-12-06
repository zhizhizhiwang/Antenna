#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int esp_err_t;
typedef unsigned nvs_handle_t;
typedef unsigned esp_partition_mmap_handle_t;
typedef struct { size_t size, erase_size; int index; } esp_partition_t;
enum {
    ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_CRC, ESP_ERR_NOT_FOUND,
    ESP_ERR_NO_MEM, ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_ARG, ESP_ERR_NVS_NOT_FOUND,
    PSAMOCK_UNUSED, PSA_SUCCESS=0, PSA_ALG_SHA_256=1, NVS_READWRITE=1,
    ESP_PARTITION_MMAP_DATA=0, MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2
};
int psa_hash_compute(int,const void *,size_t,uint8_t *,size_t,size_t *);
uint32_t esp_crc32_le(uint32_t,const uint8_t *,size_t);
const esp_partition_t *esp_partition_find_first(unsigned,int,const char *);
int esp_partition_erase_range(const esp_partition_t *,size_t,size_t);
int esp_partition_write(const esp_partition_t *,size_t,const void *,size_t);
int esp_partition_mmap(const esp_partition_t *,size_t,size_t,int,const void **,esp_partition_mmap_handle_t *);
void esp_partition_munmap(esp_partition_mmap_handle_t);
int esp_partition_read(const esp_partition_t *,size_t,void *,size_t);
void *heap_caps_malloc(size_t,unsigned);
int nvs_flash_init_partition(const char *);
int nvs_open_from_partition(const char *,const char *,int,nvs_handle_t *);
int nvs_set_blob(nvs_handle_t,const char *,const void *,size_t);
int nvs_get_blob(nvs_handle_t,const char *,void *,size_t *);
int nvs_commit(nvs_handle_t);
