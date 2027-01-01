/* Shared helpers feed LVGL's real input device, never the app callback. */
#include "sim_display.h"
#include <sys/stat.h>
static lv_point_t reader_point;
static bool reader_pressed;
static lv_indev_t* reader_pointer;
static int reader_failures;
static void reader_read(lv_indev_t* dev,lv_indev_data_t* data) {
    (void)dev;data->point=reader_point;
    data->state=reader_pressed?LV_INDEV_STATE_PRESSED:LV_INDEV_STATE_RELEASED;
}
static void reader_check(bool ok,const char* message) {
    printf("%s  %s\n",ok?"PASS":"FAIL",message);if(!ok)++reader_failures;
}
static void reader_init(void) {
    reader_failures=0;
    reader_pointer=lv_indev_create();
    lv_indev_set_type(reader_pointer,LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(reader_pointer,reader_read);
}
static void reader_tap(int x,int y) {
    lv_obj_update_layout(lv_screen_active());
    reader_point=(lv_point_t){x,y+MOS_SB_H};reader_pressed=true;lv_indev_read(reader_pointer);
    reader_pressed=false;lv_indev_read(reader_pointer);
}
static void reader_swipe(int x,int y,int end_x,int end_y) {
    lv_obj_update_layout(lv_screen_active());
    reader_point=(lv_point_t){x,y+MOS_SB_H};reader_pressed=true;lv_indev_read(reader_pointer);
    reader_point=(lv_point_t){end_x,end_y+MOS_SB_H};lv_indev_read(reader_pointer);
    reader_pressed=false;lv_indev_read(reader_pointer);
}
static void reader_shot(const char* out,const char* name) {
    mkdir(out,0777);char path[512];snprintf(path,sizeof path,"%s/%s.png",out,name);
    reader_check(sim_display_snapshot(path),name);
}
