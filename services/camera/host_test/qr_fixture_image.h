#pragma once
#include "qr_fixtures.h"
#include <stdint.h>
#include <string.h>

/* Independently encoded QR modules rendered into sensor-size grayscale frames. */
static void qr_fixture_image(uint8_t* image,const char* modules,int side,int scale,
                             int rotated,int mirrored,int inverted) {
    memset(image,inverted?0:255,640*480);
    int left=(640-side*scale)/2,top=(480-side*scale)/2;
    for(int y=0;y<side;y++) for(int x=0;x<side;x++) {
        int mx=mirrored?side-1-x:x;
        int sx=rotated?y:mx,sy=rotated?side-1-mx:y;
        uint8_t value=(modules[sy*side+sx]=='1')^inverted?0:255;
        for(int dy=0;dy<scale;dy++) for(int dx=0;dx<scale;dx++)
            image[(top+y*scale+dy)*640+left+x*scale+dx]=value;
    }
}
