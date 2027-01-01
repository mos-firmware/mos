/* Local QR scanner. UI owns widgets; the worker owns capture/decoding.
 * Completion is published with release/acquire; close never frees worker data.
 */
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "misc/cache/instance/lv_image_cache.h"
#include "mos_camera.h"
#include "camera_qr.h"
#include "shell_internal.h"
#include "mos_intents.h"
#include "mos_manifest.h"
#include "mos_time_snapshot.h"
#include "mos_web.h"
#include "mos_placement.h"
#define PREVIEW_INTERVAL_MS 3000
static lv_obj_t *page,*body,*message,*picture,*toggle;
static lv_timer_t* poll;
static lv_image_dsc_t preview;
static uint8_t* preview_bits;
static cam_image frame;
static MOS_PSRAM_BSS cam_qr_result decoded;
static atomic_int completed;
static bool busy,running,found;
static int result;
static uint32_t next_frame;
static char status[160];
static void render(void);

static void save_to_notes(void);
static void free_frame(void) {
    free(frame.pixels);frame=(cam_image){0};
}
static void worker(void* unused) {
    (void)unused;
    uint8_t* raw=NULL;cam_image next={0};
    int rc=mos_camera_capture(&raw);
    if(!rc) rc=cam_gray(raw,&next);
    free(raw);
    if(rc) {
        result=-1;
        snprintf(status,sizeof(status),"Camera unavailable (%d). Tap Scan again to retry.",rc);
    } else {
        free_frame();frame=next;
        result=cam_qr_decode(&frame,&decoded);
        snprintf(status,sizeof(status),"%s",result<0?"Not enough memory to read this frame. Try again.":
                 result==0?"QR code found":"Point at one QR code. Move closer and hold steady.");
    }
    atomic_store_explicit(&completed,1,memory_order_release);
}
static bool start(void) {
    if(busy || mos_screen_asleep() || mos_shell_overlay_captures_input() ||
       mos_shell_shade_visible()) return false;
    busy=true;
    if(!mos_shell_worker_start(worker,"camera",16384,NULL)) {
        busy=false;running=false;
        snprintf(status,sizeof(status),"Not enough memory to start the scanner. Try again.");
        return false;
    }
    return true;
}
static void draw_preview(void) {
    if(picture) {lv_obj_delete(picture);picture=NULL;}
    lv_image_cache_drop(&preview);free(preview_bits);preview_bits=NULL;
    preview=(lv_image_dsc_t){0};
    if(!frame.pixels) {
        picture=mos_label(body,"Place a QR code in front of the camera.\nThe preview updates slowly on e-ink.",mos_font_body());
        lv_obj_set_width(picture,552);lv_obj_set_pos(picture,24,270);return;
    }
    const int w=584,h=frame.h*w/frame.w,stride=(w+7)/8;
    const size_t bytes=8+(size_t)stride*h;
    preview_bits=calloc(1,bytes);
    if(!preview_bits) {
        picture=mos_label(body,"Preview unavailable. Scanning can continue.",mos_font_caption());
        lv_obj_set_width(picture,552);lv_obj_set_pos(picture,24,300);return;
    }
    preview_bits[3]=255;memset(preview_bits+4,255,4);
    static const uint8_t bayer[4][4]={{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        int gray=frame.pixels[(y*frame.h/h)*frame.w+x*frame.w/w];
        if(gray>(int)bayer[y%4][x%4]*16+7) preview_bits[8+y*stride+x/8]|=128>>(x%8);
    }
    preview=(lv_image_dsc_t){.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_I1,.w=w,.h=h,.stride=stride},.data_size=bytes,.data=preview_bits};
    picture=lv_image_create(body);lv_image_set_src(picture,&preview);
    lv_obj_set_pos(picture,(608-w)/2,130+(560-h)/2);
}
static void completion(lv_timer_t* timer) {
    (void)timer;
    if(atomic_exchange_explicit(&completed,0,memory_order_acquire)) {
        busy=false;
        if(!page) {free_frame();memset(&decoded,0,sizeof(decoded));return;}
        next_frame=lv_tick_get()+PREVIEW_INTERVAL_MS;
        ESP_LOGI("mos.qr","capture/decode result=%d",result); /* never log payloads */
        if(result==0) {found=true;running=false;render();}
        else if(result<0) {running=false;render();}
        else {
            draw_preview();lv_label_set_text(message,status);
        }
        return;
    }
    if(page && running && !busy && (int32_t)(lv_tick_get()-next_frame)>=0 &&
       !mos_screen_asleep() && !mos_shell_overlay_captures_input() && !mos_shell_shade_visible()) {
        if(!start()) render();
    }
}
bool mos_camera_visible(void) {return page!=NULL;}
void mos_camera_close(void) {
    if(!page) return;
    running=false;found=false;
    lv_obj_clean(page);page=body=message=picture=toggle=NULL;
    lv_image_cache_drop(&preview);free(preview_bits);preview_bits=NULL;
    preview=(lv_image_dsc_t){0};
    if(!busy) {free_frame();memset(&decoded,0,sizeof(decoded));}
}
static void home_cb(lv_event_t* e) {(void)e;mos_shell_home();}
static void action(lv_event_t* e) {
    int op=(int)(intptr_t)lv_event_get_user_data(e);
    if(op==1) {
        if(busy) return;
        found=false;running=true;memset(&decoded,0,sizeof(decoded));
        next_frame=lv_tick_get();
        snprintf(status,sizeof(status),"Point at one QR code. Move closer and hold steady.");
        render();
    } else if(op==3) {
        char norm[512];
        if(mos_web_normalize_url(decoded.text, norm, sizeof(norm)) != MOS_NET_OK) {
            mos_ui_toast("Not a web link");
            return;
        }
        mos_camera_close();
        if (mos_shell_web_open()) mos_shell_web_load_url(norm);
        else mos_shell_home();
    } else if(op==4) {
        save_to_notes();
    } else {
        running=!running;
        lv_label_set_text(lv_obj_get_child(toggle,0),running?"Pause":"Resume");
        if(running) next_frame=lv_tick_get();
    }
}
static lv_obj_t* button(const char* title,int x,int y,int w,int op) {
    lv_obj_t* b=mos_obj(body);mos_card_style(b,8,1);
    lv_obj_add_flag(b,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(b,x,y);lv_obj_set_size(b,w,72);
    lv_obj_center(mos_label(b,title,mos_font_body()));
    lv_obj_add_event_cb(b,action,LV_EVENT_CLICKED,(void*)(intptr_t)op);
    return b;
}
static const char* content_type(void) {
    if(decoded.binary) return "Binary QR code (hex)";
    if(!strncmp(decoded.text,"https://",8) || !strncmp(decoded.text,"http://",7)) return "Link";
    if(!strncmp(decoded.text,"WIFI:",5)) return "Wi-Fi details";
    return "Text";
}
static bool result_can_save(void) {
    if(decoded.binary || decoded.truncated) return false;
    if(strlen(decoded.text) > MOS_INTENT_QUOTE_MAX) return false;
    return true;
}
static bool result_can_open_web(void) {
    char norm[512];
    if(decoded.binary || decoded.truncated) return false;
    return mos_web_normalize_url(decoded.text, norm, sizeof(norm)) == MOS_NET_OK;
}
static void save_to_notes(void) {
    if(!result_can_save()) {
        mos_ui_toast("Save to Notes unavailable: INVALID");
        return;
    }
    mos_local_time_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    char date[MOS_INTENT_DATE_MAX + 1];
    date[0] = '\0';
    if(mos_svc_time_snapshot(&snap, (uint32_t)sizeof(snap)) != MOS_OK || !snap.valid) {
        mos_ui_toast("Save to Notes unavailable: INVALID (no clock)");
        return;
    }
    snprintf(date, sizeof(date), "%04d-%02d-%02d", (int)snap.year, (int)snap.month,
             (int)snap.day);
    if(!mos_intents_ready()) {
        mos_ui_toast("Save to Notes unavailable: UNAVAILABLE");
        return;
    }
    static mos_intent_t edit;
    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    edit.version = MOS_INTENT_VERSION;
    edit.action = MOS_INTENT_EDIT_DAILY_NOTE;
    edit.flags = 0;
    edit.chapter_index = -1;
    edit.page = -1;
    snprintf(edit.date, sizeof(edit.date), "%s", date);
    size_t qlen = strlen(decoded.text);
    if (qlen > MOS_INTENT_QUOTE_MAX) qlen = MOS_INTENT_QUOTE_MAX;
    memcpy(edit.quote, decoded.text, qlen);
    edit.quote[qlen] = '\0';
    uint32_t req_id = 0;
    const mos_result_t rc = mos_intents_submit_app("camera", MOS_PERM_USER_WRITE, &edit,
                                                  (uint32_t)sizeof(edit), &req_id);
    if(rc == MOS_OK) return;
    if(rc == MOS_ERR_BUSY) {
        mos_ui_toast("Save to Notes unavailable: BUSY");
    } else if(rc == MOS_ERR_DENIED) {
        mos_ui_toast("Save to Notes unavailable: DENIED");
    } else if(rc == MOS_ERR_INVALID) {
        mos_ui_toast("Save to Notes unavailable: INVALID");
    } else if(rc == MOS_ERR_UNSUPPORTED) {
        mos_ui_toast("Save to Notes unavailable: UNAVAILABLE");
    } else {
        mos_ui_toast("Could not save to Notes");
    }
}
static void render(void) {
    if(!page) return;
    lv_obj_clean(page);picture=toggle=NULL;
    body=mos_obj(page);lv_obj_set_pos(body,32,0);lv_obj_set_size(body,620,1120);
    lv_obj_t* back=button("Home",0,8,112,-1);
    lv_obj_remove_event_cb(back,action);lv_obj_add_event_cb(back,home_cb,LV_EVENT_CLICKED,NULL);
    lv_obj_t* title=mos_label(body,"QR Scanner",mos_font_title());lv_obj_set_pos(title,140,22);
    message=mos_label(body,status,mos_font_body());lv_obj_set_width(message,608);
    lv_obj_set_pos(message,0,730);
    if(found) {
        lv_obj_t* kind=mos_label(body,content_type(),mos_font_title());lv_obj_set_pos(kind,0,114);
        lv_obj_t* card=mos_obj(body);mos_card_style(card,8,1);
        lv_obj_set_pos(card,0,176);lv_obj_set_size(card,608,520);
        lv_obj_add_flag(card,LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_scroll_dir(card,LV_DIR_VER);
        lv_obj_t* text=mos_label(card,decoded.text[0]?decoded.text:"(empty QR code)",mos_font_body());
        lv_obj_set_pos(text,20,20);lv_obj_set_width(text,560);
        lv_label_set_long_mode(text,LV_LABEL_LONG_MODE_WRAP);

        lv_label_set_text(message,decoded.truncated?"Code found. Result exceeds the display limit; showing the beginning.":"QR code found. Scroll to read the contents.");
        if(result_can_open_web() && result_can_save()) {
            button("Open in Web",0,780,296,3);
            button("Save to Notes",312,780,296,4);
        } else if(result_can_open_web()) {
            button("Open in Web",0,780,608,3);
        } else if(result_can_save()) {
            button("Save to Notes",0,780,608,4);
        } else {
            const char* why = decoded.binary ? "Binary QR code: no text actions." :
                             decoded.truncated ? "Result is truncated: actions disabled." :
                             (strlen(decoded.text) > MOS_INTENT_QUOTE_MAX) ? "Result is too long to save exactly." :
                             "No text actions for this code.";
            lv_obj_t* note = mos_label(body, why, mos_font_caption());
            lv_obj_set_width(note, 608);
            lv_obj_set_pos(note, 0, 780);
        }
    } else {
        lv_obj_t* border=mos_obj(body);mos_card_style(border,8,1);
        lv_obj_set_pos(border,0,120);lv_obj_set_size(border,608,580);
        draw_preview();toggle=button(running?"Pause":"Resume",322,860,286,2);
    }
    button("Scan again",0,860,found?608:286,1);
    lv_obj_t* hint=mos_label(body,found?"Read locally on this device. Links and Wi-Fi details are shown for you to review.":"Keep the whole code visible with a clear border around it. Nothing is saved to the SD card.",mos_font_caption());
    lv_obj_set_width(hint,608);lv_obj_set_pos(hint,0,980);
    mos_display_request_transition();
}
bool mos_camera_open(const char* id) {
    (void)id;
    if(busy) {mos_ui_toast("Scanner is finishing the previous capture");return false;}
    page=mos_shell_app_root();running=true;found=false;next_frame=lv_tick_get();
    memset(&decoded,0,sizeof(decoded));
    snprintf(status,sizeof(status),"Point at one QR code. Move closer and hold steady.");
    if(!poll) poll=lv_timer_create(completion,120,NULL);
    render();return true;
}

#ifdef MOS_CAMERA_AUTOTEST
/* Diagnostic only: one real sensor/decoder pass, no exports or payload logs. */
void mos_camera_autotest(void) {
    static int phase;
    if(phase==0 && lv_tick_get()>8000) {mos_shell_open_app("camera");phase=1;}
    else if(phase==1 && !busy && (frame.pixels || result<0)) {
        if(result<0) ESP_LOGE("mos.qr.test","FAIL sensor/decoder result=%d",result);
        else ESP_LOGI("mos.qr.test","PASS sensor/decoder completed result=%d",result);
        mos_shell_home();phase=2;
    }
}
#endif
