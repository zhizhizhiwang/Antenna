/* The production catalog runs unchanged. These fakes model erase/program
 * interruption and the documented NVS single-key commit guarantee. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include "../module_store.c"

static esp_partition_t parts[] = {{MODULE_MAX_BYTES, 4096, 0}, {MODULE_MAX_BYTES, 4096, 1}};
static uint8_t flash[2][MODULE_MAX_BYTES], baseline[2][MODULE_MAX_BYTES], input[MODULE_MAX_BYTES];
static stored_catalog_t committed, staged, baseline_catalog;
static bool has_committed;
static jmp_buf power_cut;
static int interrupt_at, step;

static void boundary(void)
{
    if (++step==interrupt_at) longjmp(power_cut,1);
}

uint32_t esp_crc32_le(uint32_t h,const uint8_t *p,size_t n)
{
    while (n--) h=(h ^ *p++)*16777619u;
    return h;
}

int psa_hash_compute(int algorithm,const void *in,size_t n,uint8_t *out,size_t outsize,size_t *actual)
{
    assert(algorithm==PSA_ALG_SHA_256 && outsize>=32);
    uint32_t h=esp_crc32_le(2166136261u,in,n);
    for (size_t i=0;i<32;i+=4) memcpy(out+i,&h,4);
    *actual=32;
    return PSA_SUCCESS;
}

const esp_partition_t *esp_partition_find_first(unsigned type,int sub,const char *label)
{
    assert(type==0x40 && sub>=0 && sub<2 && label);
    return &parts[sub];
}
int esp_partition_erase_range(const esp_partition_t *p,size_t ofs,size_t n)
{
    assert(ofs+n<=p->size && n%p->erase_size==0);
    boundary();
    memset(flash[p->index]+ofs,255,n/2);
    boundary();
    memset(flash[p->index]+ofs+n/2,255,n-n/2);
    boundary();
    return ESP_OK;
}
int esp_partition_write(const esp_partition_t *p,size_t ofs,const void *in,size_t n)
{
    assert(ofs+n<=p->size);
    boundary();
    memcpy(flash[p->index]+ofs,in,n/2);
    boundary();
    memcpy(flash[p->index]+ofs+n/2,(const uint8_t *)in+n/2,n-n/2);
    boundary();
    return ESP_OK;
}
int esp_partition_read(const esp_partition_t *p,size_t ofs,void *out,size_t n)
{
    assert(ofs+n<=p->size);
    memcpy(out,flash[p->index]+ofs,n);
    return ESP_OK;
}
int esp_partition_mmap(const esp_partition_t *p,size_t ofs,size_t n,int mode,const void **out,esp_partition_mmap_handle_t *h)
{
    assert(ofs+n<=p->size && mode==ESP_PARTITION_MMAP_DATA);
    boundary();
    *out=flash[p->index]+ofs;
    *h=1;
    return ESP_OK;
}
void esp_partition_munmap(esp_partition_mmap_handle_t h) { assert(h==1); boundary(); }
void *heap_caps_malloc(size_t size,unsigned caps) { (void)caps; return malloc(size); }
int nvs_flash_init_partition(const char *p) { assert(!strcmp(p,"elf_meta")); return ESP_OK; }
int nvs_open_from_partition(const char *p,const char *ns,int mode,nvs_handle_t *h)
{
    assert(p && ns && mode==NVS_READWRITE);
    *h=1;
    return ESP_OK;
}
int nvs_set_blob(nvs_handle_t h,const char *key,const void *data,size_t n)
{
    assert(h==1 && !strcmp(key,"catalog") && n==sizeof(staged));
    boundary();
    memcpy(&staged,data,n);
    return ESP_OK;
}
int nvs_commit(nvs_handle_t h)
{
    assert(h==1);
    boundary();
    committed=staged;
    has_committed=true;
    boundary();
    return ESP_OK;
}
int nvs_get_blob(nvs_handle_t h,const char *key,void *data,size_t *n)
{
    assert(h==1 && !strcmp(key,"catalog") && *n==sizeof(committed));
    if (!has_committed) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(data,&committed,*n);
    return ESP_OK;
}
static void reboot(void)
{
    ready=false;
    catalog=(module_catalog_t){.current=-1};
    interrupt_at=0;
    assert(module_store_init()==ESP_OK);
}
static void deploy(char id)
{
    memset(input,id,sizeof(input));
    module_slot_t m={.size=sizeof(input),.inventory_mask=3};
    m.deployment[0]=m.artifact[0]=id;
    assert(module_digest(input,sizeof(input),m.sha256));
    assert(module_store_confirm(&m,input)==ESP_OK);
}
static char check(int slot)
{
    uint8_t *bytes;
    assert(module_store_read(slot,&bytes)==ESP_OK);
    char id=catalog.slots[slot].artifact[0];
    for (size_t i=0; i<MODULE_MAX_BYTES; i++) assert(bytes[i]==(uint8_t)id);
    free(bytes);
    return id;
}
int main(void)
{
    reboot();
    deploy('A');
    deploy('B');
    baseline_catalog=committed;
    memcpy(baseline,flash,sizeof(flash));
    step=0;
    deploy('C');
    int boundaries=step;
    assert(boundaries>=12 && check(module_current())=='C' && check(module_other_healthy(module_current()))=='B');
    for (int i=1;i<=boundaries;i++) {
        committed=baseline_catalog;
        memcpy(flash,baseline,sizeof(flash));
        reboot();
        step=0;
        interrupt_at=i;
        if (!setjmp(power_cut)) { deploy('C'); assert(0); }
        reboot();
        int current=module_current(), previous=module_other_healthy(current);
        char current_id=check(current);
        assert(current_id=='B' || current_id=='C');
        if (current_id=='C') assert(check(previous)=='B');
        else if (previous>=0) assert(check(previous)=='A');
    }
    int current=module_current();
    int previous=module_other_healthy(current);
    assert(check(current)=='C' && check(previous)=='B');
    assert(module_store_activate(current,"fresh-boot-activation")==ESP_OK);
    reboot();
    assert(module_current()==current && !strcmp(catalog.slots[current].deployment,"fresh-boot-activation"));
    assert(check(current)=='C' && check(previous)=='B' && !strcmp(catalog.slots[previous].deployment,"B"));
    assert(module_store_quarantine(catalog.slots[current].deployment)==ESP_OK);
    reboot();
    assert(catalog.disabled && module_current()<0);
    int fallback=module_other_healthy(-1);
    assert(check(fallback)=='B' && module_store_activate(fallback,"rollback")==ESP_OK);
    reboot();
    assert(!catalog.disabled && !strcmp(catalog.slots[module_current()].deployment,"rollback"));
    assert(module_store_disable()==ESP_OK && module_store_stopped("job-stop","request-stop")==ESP_OK);
    reboot();
    assert(catalog.disabled && !strcmp(catalog.stopped_request,"request-stop"));
    flash[fallback][203]^=1;
    uint8_t *data;
    assert(module_store_read(fallback,&data)==ESP_ERR_INVALID_CRC && !data);
    printf("Passed %d power cuts with two full 1 MiB ELFs, fresh activation, corruption, quarantine, rollback and stop.\n",boundaries);
    return 0;
}
