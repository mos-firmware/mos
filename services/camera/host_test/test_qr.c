#include "camera_qr.h"
#include "qr_fixture_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok,const char* message) {
    if(!ok) {fprintf(stderr,"FAIL %s\n",message);exit(1);}
    printf("PASS %s\n",message);
}
int main(void) {
    cam_image image={640,480,malloc(640*480)};
    cam_qr_result* result=malloc(sizeof(*result));
    check(image.pixels && result,"test buffers allocated");
    check(cam_qr_decode(NULL,result)==-1,"invalid input rejected");
    memset(image.pixels,255,640*480);
    check(cam_qr_decode(&image,result)==1 && !result->text[0],"blank frame has no code or stale result");
    for(int rot=0;rot<2;rot++) for(int mirror=0;mirror<2;mirror++) for(int invert=0;invert<2;invert++) {
        qr_fixture_image(image.pixels,qr_url,QR_URL_SIZE,8,rot,mirror,invert);
        check(cam_qr_decode(&image,result)==0 && !strcmp(result->text,"https://example.org/mos"),"URL decoded with rotation/mirroring/inversion");
    }
    qr_fixture_image(image.pixels,qr_wifi,QR_WIFI_SIZE,7,0,0,0);
    check(cam_qr_decode(&image,result)==0 && !strcmp(result->text,"WIFI:T:WPA;S:Mos test;P:12345678;;"),"Wi-Fi payload preserved without side effects");
    qr_fixture_image(image.pixels,qr_unicode,QR_UNICODE_SIZE,8,0,0,0);
    check(cam_qr_decode(&image,result)==0 && !strcmp(result->text,"Hello, \xe4\xb8\x96\xe7\x95\x8c") && !result->binary,"UTF-8 text preserved");
    qr_fixture_image(image.pixels,qr_binary,QR_BINARY_SIZE,8,0,0,0);
    check(cam_qr_decode(&image,result)==0 && !strcmp(result->text,"0001FF7F") && result->binary,"binary payload displayed as bounded hex");
    qr_fixture_image(image.pixels,qr_long,QR_LONG_SIZE,3,0,0,0);
    check(cam_qr_decode(&image,result)==0 && result->truncated && strlen(result->text)==CAM_QR_TEXT_CAPACITY,"large numeric payload explicitly marked truncated");
    memset(image.pixels,127,640*480);
    check(cam_qr_decode(&image,result)==1 && !result->text[0],"no-code frame clears earlier result");
    free(image.pixels);free(result);puts("QR decoder tests passed");
}
