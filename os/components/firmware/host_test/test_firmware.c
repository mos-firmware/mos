/* Compiles the actual worker/journal against fault-injectable IDF adapters. */
#include "../mos_firmware.c"
#include <assert.h>
#include <setjmp.h>

/* Partition set is switched between the peer and reader+writer profiles. */
enum { SLOT_MAX = 0x5a0000 };
static esp_partition_t slots[3] = {{0x10000, FW_SLOT_SIZE, 0x10}, {0x590000, FW_SLOT_SIZE, 0x11}, {0, 0, 0}};
static unsigned n_ota = 2;
static esp_partition_t font = {0xb10000, 0x4e0000, 0x40};
static esp_partition_t factory_part = {0xf30000, 0xc0000, 0x00};
static esp_partition_t otadata_part = {0xd000, 0x2000, 0x00};
static bool has_font = true, has_factory;
static uint8_t flash[3][SLOT_MAX];
static uint8_t factory_flash[0xc0000];
static int otadata_erases;
typedef struct { char key[16]; uint8_t data[sizeof(journal_t)]; size_t size; bool present; } kv_t;
static kv_t staged_kv[4], persisted_kv[4];
static kv_t* kv_find(kv_t* table, const char* key, bool create) {
    for (int i = 0; i < 4; ++i) if (table[i].present && !strcmp(table[i].key, key)) return &table[i];
    if (create) for (int i = 0; i < 4; ++i) if (!table[i].present) {
        table[i].present = true; snprintf(table[i].key, sizeof(table[i].key), "%s", key); return &table[i];
    }
    return NULL;
}
static int running, selected, erase_count, write_count, fail_erase, fail_write, fail_commit, nvs_full, nvs_full_hard, nvs_reclaimed;
static int verify_fail, boot_fail, accept_fail, image_state, restarts, header_writes;
static bool altered_body;
static bool runtime_quiet = true;
static bool panel_io_held, panel_io_fail;
static unsigned progress_erases, progress_writes;
static unsigned last_progress;
static mos_usbdisk_state_t usb_state = MOS_USBDISK_STATE_IDLE;
static void (*task)(void*);
static jmp_buf reboot;

esp_err_t nvs_open(const char* ns, int mode, nvs_handle_t* h) {
    (void)ns;(void)mode;*h=1;memset(staged_kv,0,sizeof(staged_kv));return 0; /* uncommitted sets are discarded */
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char* key,const void* p,size_t n) {
    (void)h; if(nvs_full)return ESP_ERR_NVS_NOT_ENOUGH_SPACE; assert(n<=sizeof(staged_kv[0].data));
    kv_t* kv=kv_find(staged_kv,key,true);assert(kv);memcpy(kv->data,p,n);kv->size=n;return 0;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char* key,void* p,size_t* n) {
    (void)h; kv_t* kv=kv_find(persisted_kv,key,false);if(!kv)return ESP_ERR_NVS_NOT_FOUND;
    assert(*n>=kv->size);memcpy(p,kv->data,kv->size);*n=kv->size;return 0;
}
esp_err_t nvs_commit(nvs_handle_t h) {
    assert(panel_io_held);
    (void)h; if(fail_commit)return -1;
    for(int i=0;i<4;++i)if(staged_kv[i].present){
        kv_t* kv=kv_find(persisted_kv,staged_kv[i].key,true);assert(kv);
        memcpy(kv->data,staged_kv[i].data,staged_kv[i].size);kv->size=staged_kv[i].size;
    }
    memset(staged_kv,0,sizeof(staged_kv));return 0;
}
esp_err_t nvs_erase_key(nvs_handle_t h,const char* key) {(void)h;(void)key;++nvs_reclaimed;if(!nvs_full_hard)nvs_full=0;return 0;}
const char* esp_err_to_name(esp_err_t e) {(void)e;return "err";}
void nvs_close(nvs_handle_t h) {(void)h;}
const esp_partition_t* esp_ota_get_running_partition(void) {return &slots[running];}
const esp_partition_t* esp_ota_get_boot_partition(void) {return &slots[selected];}
static unsigned app_count(void) {return n_ota+(has_factory?1:0);}
esp_partition_iterator_t esp_partition_find(int type,int sub,const char* name) {
    (void)sub;(void)name;return type==ESP_PARTITION_TYPE_APP&&app_count()?1:0;
}
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it) {return (unsigned)it<app_count()?it+1:0;}
const esp_partition_t* esp_partition_get(esp_partition_iterator_t it) {
    return (unsigned)(it-1)<n_ota?&slots[it-1]:&factory_part;
}
void esp_partition_iterator_release(esp_partition_iterator_t it) {(void)it;}
const esp_partition_t* esp_partition_find_first(int t,int st,const char* name) {
    (void)name;
    if(t==ESP_PARTITION_TYPE_DATA&&st==0x40)return has_font?&font:NULL;
    if(t==ESP_PARTITION_TYPE_DATA&&st==ESP_PARTITION_SUBTYPE_DATA_OTA)return &otadata_part;
    if(t==ESP_PARTITION_TYPE_APP&&st==ESP_PARTITION_SUBTYPE_APP_FACTORY)return has_factory?&factory_part:NULL;
    return NULL;
}
static int slot_index(const esp_partition_t* p) {assert(p>=slots&&p<slots+3);return (int)(p-slots);}
esp_err_t esp_partition_read(const esp_partition_t* p,size_t pos,void* out,size_t n) {
    assert(pos+n<=p->size);
    if(p==&factory_part){memcpy(out,factory_flash+pos,n);return 0;}
    memcpy(out,flash[slot_index(p)]+pos,n);return 0;
}
esp_err_t esp_partition_erase_range(const esp_partition_t* p,size_t pos,size_t n) {
    assert(panel_io_held);
    if(p==&otadata_part){assert(pos==0&&n==p->size);++otadata_erases;return 0;}
    assert(!strcmp(s_status.stage,"Erasing firmware slot"));
    assert(s_status.total==slot_cap() && s_status.completed<=pos);
    ++progress_erases;
    int i=slot_index(p);assert(i!=running);assert(pos%FW_SECTOR==0&&n==FW_SECTOR);
    assert(pos+n<=p->size);if(++erase_count==fail_erase)return -1;
    memset(flash[i]+pos,0xff,n);return 0;
}
esp_err_t esp_partition_write(const esp_partition_t* p,size_t pos,const void* data,size_t n) {
    assert(panel_io_held);
    assert(!strcmp(s_status.stage,pos?"Writing firmware":"Writing boot header"));
    assert(s_status.total==(pos?s_write_size-FW_SECTOR:FW_SECTOR));
    ++progress_writes;
    int i=slot_index(p);assert(i!=running);assert(pos+n<=p->size);
    if(++write_count==fail_write)return -1;
    if(!pos) {assert(altered_body);++header_writes;} else altered_body=true;
    memcpy(flash[i]+pos,data,n);return 0;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p) {
    if(boot_fail)return -1;
    selected=slot_index(p);return 0;
}
void esp_restart(void) {++restarts;longjmp(reboot,1);}
esp_err_t esp_ota_get_state_partition(const esp_partition_t* p,esp_ota_img_states_t* s) {(void)p;*s=image_state;return 0;}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) {if(accept_fail)return -1;image_state=0;return 0;}
static uint32_t verify_image_len = 4176; /* IMAGE_SIZE: what the running mOS measures */
esp_err_t esp_image_verify(int mode,const esp_partition_pos_t* pos,esp_image_metadata_t* meta) {
    (void)mode;(void)pos;if(meta)meta->image_len=verify_image_len;return verify_fail?-1:0;
}
static esp_app_desc_t app_desc; /* app_elf_sha256[0] names the build that is running */
const esp_app_desc_t* esp_app_get_description(void) {return &app_desc;}
int xTaskCreate(void (*fn)(void*),const char* name,int stack,void* arg,int pri,void* out) {
    (void)name;(void)stack;(void)arg;(void)pri;(void)out;assert(!task);
    assert(s_status.percent==0);last_progress=0;task=fn;return 1;
}
void vTaskDelay(int n) {
    (void)n;
    if(mos_firmware_busy()) {
        assert(s_status.percent>=last_progress&&s_status.percent<100);
        last_progress=s_status.percent;
    }
}
void vTaskDelete(void* p) {(void)p;}
bool mos_hal_sd_ready(void) {return true;}
bool mos_hal_panel_io_lock(uint32_t timeout_ms) {
    (void)timeout_ms;assert(!panel_io_held);
    if(panel_io_fail)return false;
    panel_io_held=true;return true;
}
void mos_hal_panel_io_unlock(void) {assert(panel_io_held);panel_io_held=false;}
mos_usbdisk_state_t mos_usbdisk_state(void) {return usb_state;}
bool mos_usbdisk_wait(uint32_t timeout) {(void)timeout;return true;}
const char* mos_app_running_id(void) {return NULL;}
bool mos_runtime_prepare_shutdown(void) {return runtime_quiet;}
int mos_fileshare_stop(void) {return 0;}
void mos_svc_keep_awake(bool on) {(void)on;}

static void run_task(void) {
    assert(task);void(*fn)(void*)=task;task=NULL;
    if(!setjmp(reboot))fn(NULL);
}
static void boot_host(int index) {
    running=index;selected=index;s_ready=false;atomic_store(&s_busy,false);
    memset(s_journals,0,sizeof(s_journals));memset(&s_status,0,sizeof(s_status));
    memset(s_info,0,sizeof(s_info));s_role=0;
    mos_firmware_init();mos_firmware_boot_ready();
}
static void put32(uint8_t* p,uint32_t n) {for(int i=0;i<4;++i)p[i]=(uint8_t)(n>>(8*i));}
enum { IMAGE_SIZE = 4176 };
static uint8_t image[IMAGE_SIZE];
static bool memory_read(void* ctx,uint32_t pos,void* out,size_t n) {
    if(pos+n>IMAGE_SIZE)return false;
    memcpy(out,(uint8_t*)ctx+pos,n);return true;
}
static void rehash(void) {
    uint8_t sum=0xef;
    for(int i=32;i<4128;++i)sum^=image[i];
    image[4143]=sum;assert(digest(memory_read,image,4144,image+4144));
}
static void make_image(const char* id,const char* version) {
    memset(image,0,sizeof(image));image[0]=0xe9;image[1]=1;image[12]=0x20;image[23]=1;
    put32(image+24,0x3c000020);put32(image+28,4096);put32(image+32,0xabcd5432);
    snprintf((char*)image+0x30,32,"%s",version);
    mos_fw_marker_t marker={{'M','O','S','W','I','T','C','H'},1,0,0,"","",MOS_FW_DEVICE};
    snprintf(marker.id,sizeof(marker.id),"%s",id);snprintf(marker.name,sizeof(marker.name),"%s",id);
    memcpy(image+MOS_FW_MARKER_OFFSET,&marker,sizeof(marker));rehash();
}
static void source(const char* name) {
    char path[256];snprintf(path,sizeof(path),SOURCE_DIR "/%s",name);
    FILE* f=fopen(path,"wb");assert(f);assert(fwrite(image,1,sizeof(image),f)==sizeof(image));assert(!fclose(f));
}
static void start(mos_firmware_action_t action,const char* name) {
    assert(mos_firmware_start(action,name));run_task();
}

static fw_table_t peer_table(void) {
    fw_table_t t;memset(&t,0,sizeof(t));
    t.ota[0]=(fw_part_t){0x10000,FW_PEER_SLOT};t.ota[1]=(fw_part_t){0x590000,FW_PEER_SLOT};
    t.has_ota[0]=t.has_ota[1]=true;t.ota_count=2;t.has_font=true;t.font=(fw_part_t){0xb10000,0x4e0000};
    return t;
}
static fw_table_t triple_table(void) {
    fw_table_t t;memset(&t,0,sizeof(t));
    t.ota[0]=(fw_part_t){0x10000,FW_TRIPLE_MOS};t.ota[1]=(fw_part_t){0x490000,FW_TRIPLE_READER};
    t.ota[2]=(fw_part_t){0xa30000,FW_TRIPLE_WRITER};t.has_ota[0]=t.has_ota[1]=t.has_ota[2]=true;
    t.ota_count=3;t.has_factory=true;t.factory=(fw_part_t){0xf30000,FW_TRIPLE_RECOVERY};
    return t;
}
static void layout_tests(void) {
    fw_table_t t=peer_table();
    fw_layout_t l=fw_layout_classify(&t,0x10000);
    assert(l.kind==FW_LAYOUT_PEER&&l.roles==1&&l.slot[0].address==0x590000);
    l=fw_layout_classify(&t,0x590000);assert(l.kind==FW_LAYOUT_PEER&&l.slot[0].address==0x10000);
    assert(fw_layout_classify(&t,0x123000).kind==FW_LAYOUT_NONE);
    t=peer_table();t.has_font=false;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=peer_table();t.has_factory=true;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=peer_table();t.ota[1].size=0x500000;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=triple_table();l=fw_layout_classify(&t,0x10000);
    assert(l.kind==FW_LAYOUT_TRIPLE&&l.roles==2&&l.slot[0].address==0x490000&&l.slot[1].address==0xa30000);
    assert(l.slot[0].size==FW_TRIPLE_READER&&l.slot[1].size==FW_TRIPLE_WRITER);
    /* mOS only ever runs from ota_0; a firmware slot must not host the host. */
    assert(fw_layout_classify(&t,0x490000).kind==FW_LAYOUT_NONE);
    t=triple_table();t.has_factory=false;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=triple_table();t.has_font=true;t.font=(fw_part_t){0xb10000,0x4e0000};
    assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=triple_table();t.ota[2].size=0x4c0000;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=triple_table();t.factory.address=0xf20000;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    t=triple_table();t.ota_count=4;assert(fw_layout_classify(&t,0x10000).kind==FW_LAYOUT_NONE);
    /* Capacity is per slot: an image just over a slot is rejected, at the slot is accepted. */
    fw_image_t inspected;
    assert(role_id_allowed(0,"microslate")&&role_id_allowed(0,"anything")); /* peer layout is permissive */
    make_image("crosspoint","1");
    assert(!fw_inspect(memory_read,image,sizeof(image),sizeof(image)-1,false,digest,&inspected));
    assert(fw_inspect(memory_read,image,sizeof(image),sizeof(image),false,digest,&inspected));
}
static bool image_in_slot(int index) {return flash[index][0]==0xe9;}
static void setup_triple(void) {
    slots[0]=(esp_partition_t){0x10000,FW_TRIPLE_MOS,0x10};
    slots[1]=(esp_partition_t){0x490000,FW_TRIPLE_READER,0x11};
    slots[2]=(esp_partition_t){0xa30000,FW_TRIPLE_WRITER,0x12};
    n_ota=3;has_font=false;has_factory=true;otadata_erases=0;
    memset(flash,0xff,sizeof(flash));memset(factory_flash,0xff,sizeof(factory_flash));
    memset(persisted_kv,0,sizeof(persisted_kv));
    make_image("mos","old");memcpy(flash[0],image,sizeof(image));
}
static fw_trial_t* trial_record(void) {
    kv_t* kv=kv_find(persisted_kv,FW_TRIAL_KEY,false);
    assert(kv&&kv->size==sizeof(fw_trial_t));return (fw_trial_t*)kv->data;
}
/* Recovery's part, simulated: write the requested image to ota_0, clear the request. */
static void recovery_writes(const uint8_t* bytes,uint8_t elf) {
    memcpy(flash[0],bytes,IMAGE_SIZE);app_desc.app_elf_sha256[0]=elf;
    kv_t* r=kv_find(persisted_kv,FW_HOSTUPD_KEY,false);if(r)memset(r,0,sizeof(*r));
}
static void boot_may_restart(void) {if(!setjmp(reboot))boot_host(0);}
static void rollback_tests(const uint8_t* old_bytes,const fw_image_t* new_image) {
    uint8_t new_bytes[IMAGE_SIZE];
    FILE* f=fopen(SOURCE_DIR "/mos.bin","rb");assert(f&&fread(new_bytes,1,IMAGE_SIZE,f)==IMAGE_SIZE);fclose(f);
    /* The hand-off saved the running mOS to the SD cache and started a trial. */
    fw_trial_t* t=trial_record();
    assert(t->state==TRIAL_RUNNING&&t->attempts==0&&t->prev_size==IMAGE_SIZE&&t->prev_elf[0]==0);
    fw_image_t prev;memcpy(prev.hash,t->prev_hash,32);char path[256];cache_path(&prev,path);
    uint8_t saved[IMAGE_SIZE];f=fopen(path,"rb");assert(f&&fread(saved,1,IMAGE_SIZE,f)==IMAGE_SIZE);fclose(f);
    assert(!memcmp(saved,old_bytes,IMAGE_SIZE));
    assert(memcmp(t->prev_hash,new_image->hash,32));
    /* The new build fails to stay up: three starts are allowed, the fourth restores. */
    recovery_writes(new_bytes,0x0b);
    int before=restarts,erased=otadata_erases;
    for(unsigned i=1;i<=FW_TRIAL_TRIES;++i){
        boot_may_restart();
        assert(restarts==before&&trial_record()->attempts==i&&trial_record()->state==TRIAL_RUNNING);
    }
    boot_may_restart();
    assert(restarts==before+1&&otadata_erases==erased+1&&trial_record()->state==TRIAL_ROLLED_BACK);
    kv_t* r=kv_find(persisted_kv,FW_HOSTUPD_KEY,false);
    assert(r&&r->size==sizeof(fw_hostupd_t));
    assert(!memcmp(((fw_hostupd_t*)r->data)->hash,prev.hash,32)&&((fw_hostupd_t*)r->data)->size==IMAGE_SIZE);
    /* Back on the old build: the shell hears about it once, the trial is over. */
    recovery_writes(old_bytes,0);
    boot_may_restart();
    assert(restarts==before+1&&trial_record()->state==TRIAL_NONE);
    assert(mos_firmware_take_rollback_notice()&&!mos_firmware_take_rollback_notice());
    boot_may_restart();assert(!mos_firmware_take_rollback_notice());
    /* A build that stays up is kept: confirm ends the trial, later starts count nothing. */
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));run_task();
    atomic_store(&s_busy,false);
    assert(restarts==before+2&&trial_record()->state==TRIAL_RUNNING);
    recovery_writes(new_bytes,0x0b);
    boot_may_restart();assert(trial_record()->attempts==1);
    mos_firmware_confirm_boot();assert(trial_record()->state==TRIAL_NONE);
    for(int i=0;i<FW_TRIAL_TRIES+1;++i){boot_may_restart();assert(restarts==before+2&&trial_record()->state==TRIAL_NONE);}
    assert(!mos_firmware_take_rollback_notice());
    /* An update that never applied (the old build starts again) just ends the trial. */
    recovery_writes(old_bytes,0);
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));run_task();
    atomic_store(&s_busy,false);
    assert(restarts==before+3&&trial_record()->state==TRIAL_RUNNING);
    recovery_writes(old_bytes,0);
    boot_may_restart();
    assert(restarts==before+3&&trial_record()->state==TRIAL_NONE&&!mos_firmware_take_rollback_notice());
    /* No copy of the running mOS, no update. */
    verify_image_len=0;erased=otadata_erases;
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));run_task();
    verify_image_len=IMAGE_SIZE;
    mos_firmware_status_t st;mos_firmware_status(&st);
    assert(restarts==before+3&&otadata_erases==erased&&strstr(st.message,"copy of the current mOS"));
    printf("rollback tests: ok\n");
}
static void triple_tests(void) {
    char path[256];
    setup_triple();
    boot_host(0);
    assert(s_ready&&s_layout&&s_fwl.kind==FW_LAYOUT_TRIPLE&&mos_firmware_roles()==2);
    mos_firmware_status_t st;
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER,&st);assert(st.enabled&&!st.installed);
    /* Role allow-list: an image's marker id must match the role it installs into. */
    {
        int erases=erase_count;
        make_image("crosspoint","wrong");source("tri-wrong.bin");
        assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_INSTALL,"tri-wrong.bin"));run_task();
        assert(erase_count==erases&&!image_in_slot(2)&&!s_journals[1].pending&&!s_journals[1].image.size);
        mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER,&st);
        assert(strstr(st.message,"Not a writer firmware")&&!st.installed&&!st.pending);
        make_image("microslate","wrong");source("tri-wrong.bin");
        assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_INSTALL,"tri-wrong.bin"));run_task();
        assert(erase_count==erases&&!image_in_slot(1)&&!s_journals[0].pending&&!s_journals[0].image.size);
        mos_firmware_role_status(MOS_FIRMWARE_ROLE_READER,&st);
        assert(strstr(st.message,"Not a reader firmware")&&!st.installed);
        make_image("mos","wrong");source("tri-wrong.bin");
        assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_INSTALL,"tri-wrong.bin"));run_task();
        assert(erase_count==erases&&!image_in_slot(1));
        /* Every allowed id installs into its own role. */
        const char* readers[]={"crossink","crosspoint"};
        const char* writers[]={"xtype","draftling","microslate"};
        for(unsigned i=0;i<2;++i){
            make_image(readers[i],"ok");source("tri-ok.bin");
            assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_INSTALL,"tri-ok.bin"));run_task();
            assert(image_in_slot(1)&&!strcmp(s_journals[0].image.marker.id,readers[i]));
        }
        for(unsigned i=0;i<3;++i){
            make_image(writers[i],"ok");source("tri-ok.bin");
            assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_INSTALL,"tri-ok.bin"));run_task();
            assert(image_in_slot(2)&&!strcmp(s_journals[1].image.marker.id,writers[i]));
        }
        setup_triple();boot_host(0); /* start the slot-isolation flow below from empty slots */
    }
    /* Reader and writer install into their own slots and journals. */
    make_image("crosspoint","reader-1");source("tri-reader.bin");
    assert(!mos_firmware_role_start((mos_firmware_role_t)2,MOS_FIRMWARE_INSTALL,"tri-reader.bin"));
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_INSTALL,"tri-reader.bin"));run_task();
    assert(image_in_slot(1)&&!image_in_slot(2)&&installed()&&!s_journals[0].pending);
    uint8_t reader_copy[sizeof(image)];memcpy(reader_copy,flash[1],sizeof(reader_copy));
    make_image("microslate","writer-1");source("tri-writer.bin");
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_INSTALL,"tri-writer.bin"));run_task();
    assert(image_in_slot(2)&&!memcmp(flash[1],reader_copy,sizeof(reader_copy)));
    assert(!strcmp(s_journals[1].image.marker.id,"microslate")&&!strcmp(s_journals[0].image.marker.id,"crosspoint"));
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_READER,&st);
    assert(st.installed&&!strcmp(st.id,"crosspoint")&&st.slot==0x490000);
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER,&st);
    assert(st.installed&&!strcmp(st.id,"microslate")&&st.slot==0xa30000);
    assert(kv_find(persisted_kv,"journal",false)&&kv_find(persisted_kv,"journal_w",false));
    /* A failed writer reinstall leaves the reader installed and only the writer pending. */
    make_image("microslate","writer-2");source("tri-writer.bin");
    fail_write=write_count+2;
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_INSTALL,"tri-writer.bin"));run_task();
    fail_write=0;
    assert(s_journals[1].pending&&!s_journals[0].pending&&!image_in_slot(2)&&!memcmp(flash[1],reader_copy,sizeof(reader_copy)));
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_READER,&st);assert(st.installed&&!st.pending);
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER,&st);assert(!st.installed&&st.pending);
    /* Reboot retries only the pending role. */
    boot_host(0);assert(task);run_task();
    assert(!s_journals[1].pending&&image_in_slot(2)&&!s_journals[0].pending);
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER,&st);assert(st.installed&&!strcmp(st.version,"writer-2"));
    /* Launch selects the requested role's slot. */
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_LAUNCH,NULL));
    int before=restarts;run_task();assert(selected==2&&restarts==before+1);
    boot_host(0);
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_LAUNCH,NULL));
    before=restarts;run_task();assert(selected==1&&restarts==before+1);
    /* Removing the writer keeps the reader and the writer's saved copy. */
    boot_host(0);
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER,MOS_FIRMWARE_REMOVE,NULL));run_task();
    assert(!image_in_slot(2)&&image_in_slot(1)&&!s_journals[1].image.size&&s_journals[0].image.size);
    cache_path(&s_journals[0].image,path);assert(fopen(path,"rb"));
    /* mOS update: refused without the recovery app, then handed off to it. */
    make_image("mos","new");source("mos.bin");
    uint8_t mos_copy[sizeof(image)];memcpy(mos_copy,flash[0],sizeof(mos_copy));
    boot_host(0);before=restarts;
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));run_task();
    assert(restarts==before&&!otadata_erases&&!kv_find(persisted_kv,FW_HOSTUPD_KEY,false));
    make_image("mos","recovery-but-wrong-id");memcpy(factory_flash,image,sizeof(image)); /* id "mos" is not the recovery */
    boot_host(0);
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));run_task();
    assert(restarts==before&&!otadata_erases);
    make_image("mos-recovery","recovery-1");memcpy(factory_flash,image,sizeof(image));
    make_image("mos","new");
    boot_host(0);
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos.bin"));
    run_task();
    assert(restarts==before+1&&otadata_erases==1&&!memcmp(flash[0],mos_copy,sizeof(mos_copy)));
    kv_t* request=kv_find(persisted_kv,FW_HOSTUPD_KEY,false);
    assert(request&&request->size==sizeof(fw_hostupd_t));
    atomic_store(&s_busy,false); /* the simulated restart left the worker marked busy */
    fw_image_t mos_new;FILE* mf=fopen(SOURCE_DIR "/mos.bin","rb");assert(mf);
    assert(inspect_file(mf,true,&mos_new));fclose(mf);
    assert(!memcmp(((fw_hostupd_t*)request->data)->hash,mos_new.hash,32));
    cache_path(&mos_new,path);FILE* saved=fopen(path,"rb");assert(saved);fclose(saved);
    rollback_tests(mos_copy,&mos_new);
    /* A firmware image is not an mOS update, even with the recovery app present. */
    make_image("crosspoint","not-mos");source("fw.bin");
    boot_host(0);before=restarts;int erased=otadata_erases;
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"fw.bin"));run_task();
    assert(restarts==before&&otadata_erases==erased);
    /* A pending firmware reinstall blocks the update. */
    make_image("mos","newer");source("mos2.bin");
    boot_host(0);
    s_journals[1].pending=PENDING_INSTALL;
    before=restarts;erased=otadata_erases;
    assert(mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER,MOS_FIRMWARE_UPDATE_HOST,"mos2.bin"));run_task();
    assert(restarts==before&&otadata_erases==erased);
}
int main(int argc, char** argv) {
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--inspect")) {
        /* Optional role selects the reader+writer capacities instead of the peer slot. */
        if (argc == 4) {
            s_fwl.kind = FW_LAYOUT_TRIPLE;
            s_fwl.slot[0].size = FW_TRIPLE_READER;
            s_fwl.slot[1].size = FW_TRIPLE_WRITER;
            s_role = !strcmp(argv[3], "writer");
        }
        FILE* f = fopen(argv[2], "rb");
        fw_image_t info;
        bool host = false;
        if (!f || (!inspect_file(f, false, &info) && !(host = inspect_file(f, true, &info)))) {
            if (f) fclose(f);
            fprintf(stderr, "Image rejected: invalid image/marker/device or larger than its slot\n");
            return 1;
        }
        fclose(f);
        printf("Image accepted: %s version=%s size=%u slot_headroom=%u\n", info.marker.id, info.version,
               info.size, (host ? host_cap() : slot_cap()) - info.size);
        return 0;
    }
    char path[256];
    const char* dirs[]={MOS_FW_SD_ROOT,SOURCE_DIR,MOS_FW_SD_ROOT "/metalio",MOS_FW_SD_ROOT "/metalio/e-ink",CACHE_DIR};
    for(unsigned i=0;i<sizeof(dirs)/sizeof(dirs[0]);++i)assert(!mkdir(dirs[i],0700));
    memset(flash,0xff,sizeof(flash));
    make_image("mos","old");memcpy(flash[0],image,sizeof(image));
    boot_host(0);assert(s_ready&&s_layout&&s_fwl.kind==FW_LAYOUT_PEER&&mos_firmware_roles()==1);
    fw_image_t inspected;
    assert(role_id_allowed(0,"microslate")&&role_id_allowed(0,"anything")); /* peer layout is permissive */
    make_image("crosspoint","1");
    assert(fw_inspect(memory_read,image,sizeof(image),FW_SLOT_SIZE,false,digest,&inspected));
    image[350]^=1;assert(!fw_inspect(memory_read,image,sizeof(image),FW_SLOT_SIZE,false,digest,&inspected));
    image[350]^=1;image[12]=9;rehash();assert(!fw_inspect(memory_read,image,sizeof(image),FW_SLOT_SIZE,false,digest,&inspected));
    make_image("crosspoint","1");
    mos_fw_marker_t* marker=(void*)(image+MOS_FW_MARKER_OFFSET);
    strcpy(marker->devices,"metalio_eink4_plus_fake");rehash();
    assert(!fw_inspect(memory_read,image,sizeof(image),FW_SLOT_SIZE,false,digest,&inspected));
    strcpy(marker->devices,MOS_FW_DEVICE);memcpy(marker->magic,"MSSWITCH",8);rehash();
    assert(!fw_inspect(memory_read,image,sizeof(image),FW_SLOT_SIZE,false,digest,&inspected));
    make_image("crosspoint","1");source("reader.bin");
    assert(!mos_firmware_start(MOS_FIRMWARE_INSTALL,"../reader.bin"));
    runtime_quiet=false;
    assert(!mos_firmware_start(MOS_FIRMWARE_INSTALL,"reader.bin")&&!task&&!erase_count&&!mos_firmware_busy());
    runtime_quiet=true;
    usb_state=MOS_USBDISK_STATE_UNSUPPORTED; /* SD maintenance does not require MSC */
    fail_commit=1;start(MOS_FIRMWARE_INSTALL,"reader.bin");assert(!erase_count);fail_commit=0;
    /* Full NVS that cannot be reclaimed: vendor keys are tried, the install stops before erasing the slot. */
    nvs_full=nvs_full_hard=1;nvs_reclaimed=0;start(MOS_FIRMWARE_INSTALL,"reader.bin");
    assert(nvs_reclaimed>0&&!erase_count&&!s_journal.image.size);nvs_full=nvs_full_hard=0;
    /* The cleanup list must free enough for a journal and never name a key a companion uses. */
    const struct { const char* ns; const char* key; } kept[]={{"reader","id"},{"reader","tag"},{"reader","reinst"},
        {"ui_prefs","writeMode"},{"ble_kb","kb_count"},{"ble_kb","kb_0_map"},{"ble_kb","last_kb"}};
    unsigned stock_reader=0;
    for(size_t i=0;i<sizeof(VENDOR_DEAD_KEYS)/sizeof(VENDOR_DEAD_KEYS[0]);++i){
        assert(strlen(VENDOR_DEAD_KEYS[i].key)<=15);
        if(!strcmp(VENDOR_DEAD_KEYS[i].ns,"reader"))++stock_reader;
        for(size_t k=0;k<sizeof(kept)/sizeof(kept[0]);++k)
            assert(strcmp(VENDOR_DEAD_KEYS[i].ns,kept[k].ns)||strcmp(VENDOR_DEAD_KEYS[i].key,kept[k].key));
    }
    assert(stock_reader>=40);
    usb_state=MOS_USBDISK_STATE_IDLE;
    panel_io_fail=true;int before_lock_failure=erase_count;
    start(MOS_FIRMWARE_INSTALL,"reader.bin");
    assert(erase_count==before_lock_failure&&!panel_io_held);
    panel_io_fail=false;
    fail_write=1;start(MOS_FIRMWARE_INSTALL,"reader.bin");assert(s_journal.pending==PENDING_INSTALL);
    assert(s_status.percent<100);
    assert(flash[1][0]==0xff&&flash[0][0]==0xe9);fail_write=0;
    fail_erase=erase_count+50;start(MOS_FIRMWARE_RESTORE,NULL);
    assert(s_journal.pending&&flash[1][0]==0xff&&flash[0][0]==0xe9);fail_erase=0;
    fail_write=write_count+2;start(MOS_FIRMWARE_RESTORE,NULL);
    assert(s_journal.pending&&flash[1][0]==0xff);fail_write=0;
    /* Power loss/reboot retries the persisted install; first-sector-last. */
    boot_host(0);assert(task);run_task();assert(installed()&&!s_journal.pending&&selected==0&&header_writes);
    assert(progress_erases&&progress_writes&&!panel_io_held);
    assert(s_status.percent==100);
    char meta[256], hash[65];
    snprintf(meta,sizeof(meta),SOURCE_DIR "/reader.bin.txt");
    for(unsigned i=0;i<32;++i)snprintf(hash+i*2,3,"%02x",s_journal.image.hash[i]);
    FILE* sidecar=fopen(meta,"wb");assert(sidecar);
    fprintf(sidecar,"reader-release\n%u\n%s\n",s_journal.image.size,hash);fclose(sidecar);
    start(MOS_FIRMWARE_INSTALL,"reader.bin");assert(!strcmp(s_journal.image.version,"reader-release"));
    sidecar=fopen(meta,"wb");assert(sidecar);fprintf(sidecar,"wrong-tag\n1\n%s\n",hash);fclose(sidecar);
    int before_tag_failure=erase_count;start(MOS_FIRMWARE_INSTALL,"reader.bin");
    assert(erase_count==before_tag_failure&&!strcmp(s_journal.image.version,"reader-release"));
    sidecar=fopen(meta,"wb");assert(sidecar);
    fprintf(sidecar,"reader-release\n%u\n%s\n",s_journal.image.size,hash);fclose(sidecar);
    /* Repair a corrupt saved copy by selecting the original SD source again. */
    cache_path(&s_journal.image,path);
    FILE* corrupt=fopen(path,"r+b");assert(corrupt);assert(!fseek(corrupt,1000,SEEK_SET));
    assert(fputc(0xaa,corrupt)!=EOF);assert(!fclose(corrupt));
    start(MOS_FIRMWARE_INSTALL,"reader.bin");assert(installed()&&!s_journal.pending);
    FILE* repaired=open_cache();assert(repaired);fclose(repaired);
    /* Wrong checksum/source does not destroy the installed image. */
    make_image("crosspoint","bad");image[1000]^=1;source("bad.bin");
    int erases=erase_count;start(MOS_FIRMWARE_INSTALL,"bad.bin");assert(erase_count==erases&&installed());
    /* Host update refuses a damaged/missing saved copy before erasure. */
    cache_path(&s_journal.image,path);char moved[300];snprintf(moved,sizeof(moved),"%s.saved",path);
    assert(!rename(path,moved));make_image("mos","new");source("mos.bin");
    start(MOS_FIRMWARE_UPDATE_HOST,"mos.bin");assert(erase_count==erases&&!s_journal.pending);
    assert(!rename(moved,path));
    /* Failed boot selection leaves old host and durable pending update. */
    boot_fail=1;start(MOS_FIRMWARE_UPDATE_HOST,"mos.bin");boot_fail=0;
    assert(s_journal.pending==PENDING_UPDATE&&flash[0][0]==0xe9);
    boot_host(0);assert(!task);erases=erase_count;
    start(MOS_FIRMWARE_RESTORE,NULL);assert(erase_count==erases); /* never overwrite new host from old boot */
    start(MOS_FIRMWARE_UPDATE_HOST,"mos.bin");assert(selected==1&&restarts==1);
    /* Acceptance failure preserves old host; then missing SD preserves it too. */
    image_state=ESP_OTA_IMG_PENDING_VERIFY;accept_fail=1;boot_host(1);
    assert(!s_ready&&!task&&flash[0][0]==0xe9);accept_fail=0;
    assert(!rename(path,moved));boot_host(1);assert(task);run_task();
    assert(s_journal.pending==PENDING_UPDATE&&flash[0][0]==0xe9);
    assert(!rename(moved,path));verify_fail=1;
    start(MOS_FIRMWARE_RESTORE,NULL);assert(s_journal.pending&&flash[0][0]==0xff);verify_fail=0;
    /* Retry restores firmware into old host slot; host stays selected. */
    start(MOS_FIRMWARE_RESTORE,NULL);assert(installed()&&!s_journal.pending&&selected==1);
    start(MOS_FIRMWARE_LAUNCH,NULL);assert(selected==0&&restarts==2);
    boot_host(1);fail_commit=1;start(MOS_FIRMWARE_REMOVE,NULL);
    assert(s_journal.image.size&&flash[0][0]==0xff);fail_commit=0;
    start(MOS_FIRMWARE_REMOVE,NULL);assert(!s_journal.image.size&&flash[0][0]==0xff);
    assert(fopen(path,"rb")); /* saved copy kept */
    /* A different layout cannot write flash. */
    slots[0].size=0x500000;boot_host(1);assert(!s_layout&&!mos_firmware_start(MOS_FIRMWARE_INSTALL,"reader.bin"));
    slots[0].size=FW_SLOT_SIZE;
    /* Host-only update (no installed firmware) still swaps and clears pending. */
    boot_host(1);start(MOS_FIRMWARE_UPDATE_HOST,"mos.bin");
    assert(selected==0&&s_journal.pending==PENDING_UPDATE);
    boot_host(0);assert(task);run_task();assert(!s_journal.pending&&!s_journal.image.size);
    layout_tests();
    triple_tests();
    puts("firmware host: validation, journal, failures, slot swap, acceptance, retry, launch and removal PASS");
    return 0;
}
