#include "camera_qr.h"
#include "third_party/quirc/lib/quirc.h"
#include <stdlib.h>
#include <string.h>

/* The decoder's code/data objects exceed an ESP task's stack budget. */
typedef struct { struct quirc_code code; struct quirc_data data; } workspace;

static int utf8_width(const uint8_t* p, size_t remaining) {
    unsigned c=p[0];
    if(c<0x80) return (c>=32 || c=='\n' || c=='\r' || c=='\t') && c!=127 ? 1 : 0;
    int n=c>=0xc2 && c<=0xdf?2:c>=0xe0 && c<=0xef?3:c>=0xf0 && c<=0xf4?4:0;
    if(!n || remaining<(size_t)n) return 0;
    for(int i=1;i<n;i++) if((p[i]&0xc0)!=0x80) return 0;
    if((c==0xe0 && p[1]<0xa0) || (c==0xed && p[1]>=0xa0) ||
       (c==0xf0 && p[1]<0x90) || (c==0xf4 && p[1]>=0x90)) return 0;
    return n;
}

static void format(const struct quirc_data* data, cam_qr_result* out) {
    size_t len=(size_t)data->payload_len,pos=0;
    while(pos<len) {
        int n=utf8_width(data->payload+pos,len-pos);
        if(!n) {out->binary=true;break;}
        pos+=(size_t)n;
    }
    size_t used=0;
    if(out->binary) {
        static const char hex[]="0123456789ABCDEF";
        for(pos=0;pos<len && used+2<=CAM_QR_TEXT_CAPACITY;pos++) {
            out->text[used++]=hex[data->payload[pos]>>4];
            out->text[used++]=hex[data->payload[pos]&15];
        }
    } else {
        for(pos=0;pos<len;) {
            int n=utf8_width(data->payload+pos,len-pos);
            if(used+(size_t)n>CAM_QR_TEXT_CAPACITY) break;
            memcpy(out->text+used,data->payload+pos,(size_t)n);
            used+=(size_t)n;pos+=(size_t)n;
        }
    }
    out->text[used]=0;out->truncated=pos<len;
}

int cam_qr_decode(const cam_image* image, cam_qr_result* out) {
    if(!out) return -1;
    memset(out,0,sizeof(*out));
    if(!image || !image->pixels || image->w<1 || image->h<1 ||
       image->w>640 || image->h>640 || (size_t)image->w*image->h>640*480) return -1;
    struct quirc* decoder=quirc_new();
    workspace* work=malloc(sizeof(*work));
    if(!decoder || !work || quirc_resize(decoder,image->w,image->h)) {
        if(decoder) quirc_destroy(decoder);
        free(work);return -1;
    }
    int result=1;
    for(int invert=0;invert<2 && result==1;invert++) {
        uint8_t* pixels=quirc_begin(decoder,NULL,NULL);
        size_t size=(size_t)image->w*image->h;
        if(!invert) memcpy(pixels,image->pixels,size);
        else for(size_t i=0;i<size;i++) pixels[i]=255-image->pixels[i];
        quirc_end(decoder);
        for(int i=0;i<quirc_count(decoder);i++) {
            quirc_extract(decoder,i,&work->code);
            quirc_decode_error_t err=quirc_decode(&work->code,&work->data);
            if(err==QUIRC_ERROR_DATA_ECC) {
                quirc_flip(&work->code);err=quirc_decode(&work->code,&work->data);
            }
            if(!err) {format(&work->data,out);result=0;break;}
        }
    }
    quirc_destroy(decoder);free(work);return result;
}
