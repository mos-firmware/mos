/* Local image/document pipeline. No LVGL or ESP dependency, host-testable. */
#include "camera_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint8_t luma(unsigned r,unsigned g,unsigned b) { return (77*r+150*g+29*b+128)>>8; }
static void rgb(const uint8_t* p,unsigned* r,unsigned* g,unsigned* b) {
    unsigned v=((unsigned)p[0]<<8)|p[1];
    *r=((v>>11)&31)*255/31; *g=((v>>5)&63)*255/63; *b=(v&31)*255/31;
}
int cam_gray(const uint8_t* raw, cam_image* out) {
    if(!raw || !out) return -1;
    *out=(cam_image){640,480,malloc(640*480)};
    if(!out->pixels) return -1;
    for(int i=0;i<640*480;i++) { unsigned r,g,b; rgb(raw+2*i,&r,&g,&b); out->pixels[i]=luma(r,g,b); }
    return 0;
}
int cam_scan(const cam_image* src,cam_image* out,const int m[4],int rotate,int contrast) {
    if(!src || !src->pixels || !out || !m || src->w<1 || src->h<1 || src->w>640 || src->h>640) return -1;
    for(int i=0;i<4;i++) if(m[i]<0 || m[i]>35) return -1;
    int x0=src->w*m[0]/100,y0=src->h*m[2]/100;
    int w=src->w-x0-src->w*m[1]/100,h=src->h-y0-src->h*m[3]/100;
    if(w<1 || h<1) return -1;
    *out=(cam_image){rotate ? h:w,rotate ? w:h,malloc((size_t)w*h)};
    size_t stride=(size_t)src->w+1;
    uint32_t* integral=calloc(stride*((size_t)src->h+1),sizeof(uint32_t));
    if(!out->pixels || !integral) { free(out->pixels); out->pixels=NULL; free(integral); return -1; }
    for(int y=0;y<src->h;y++) {
        uint32_t sum=0;
        for(int x=0;x<src->w;x++) {
            sum+=src->pixels[y*src->w+x];
            integral[(y+1)*stride+x+1]=integral[y*stride+x+1]+sum;
        }
    }
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        int sx=x+x0,sy=y+y0;
        int a=sx>15?sx-15:0,b=sy>15?sy-15:0;
        int c=sx+16<src->w?sx+16:src->w,d=sy+16<src->h?sy+16:src->h;
        unsigned sum=integral[d*stride+c]-integral[b*stride+c]-integral[d*stride+a]+integral[b*stride+a];
        int mean=(int)(sum/((c-a)*(d-b)));
        uint8_t v=(int)src->pixels[sy*src->w+sx] < mean-contrast ? 0:255;
        int dx=rotate?h-1-y:x,dy=rotate?x:y;
        out->pixels[dy*out->w+dx]=v;
    }
    free(integral);
    return 0;
}

/* All exports stage in the same directory. A failed write preserves an existing PDF. */
static FILE* stage(const char* path,char temp[300]) {
    if(!path || strlen(path)>280) return NULL;
    snprintf(temp,300,"%s.tmp",path);
    return fopen(temp,"wb");
}
static int finish(FILE* f,const char* temp,const char* path,int ok) {
    if(fflush(f)!=0 || ferror(f)) ok=0;
    if(ok && fsync(fileno(f))!=0) ok=0;
    if(fclose(f)!=0) ok=0;
    /* FAT rename cannot replace. PDFs use new revision names; never overwrite captures. */
    if(ok && access(path,F_OK)==0) ok=0;
    if(ok && rename(temp,path)==0) return 0;
    remove(temp);
    return -1;
}
static void put32(uint8_t* p,unsigned n) { for(int i=0;i<4;i++) p[i]=n>>(8*i); }
static unsigned get32(const uint8_t* p) { return p[0]|((unsigned)p[1]<<8)|((unsigned)p[2]<<16)|((unsigned)p[3]<<24); }
int cam_save_bmp(const char* path,const uint8_t* raw) {
    if(!raw) return -1;
    char temp[300]; FILE* f=stage(path,temp); if(!f) return -1;
    uint8_t hdr[54]={0}; hdr[0]='B';hdr[1]='M';put32(hdr+2,54+640*480*3);put32(hdr+10,54);
    put32(hdr+14,40);put32(hdr+18,640);put32(hdr+22,480);hdr[26]=1;hdr[28]=24;
    fwrite(hdr,1,54,f);
    uint8_t row[640*3];
    for(int y=479;y>=0;y--) {
        for(int x=0;x<640;x++) {unsigned r,g,b;rgb(raw+(y*640+x)*2,&r,&g,&b);row[x*3]=b;row[x*3+1]=g;row[x*3+2]=r;}
        fwrite(row,1,sizeof(row),f);
    }
    return finish(f,temp,path,1);
}
int cam_save_pbm(const char* path,const cam_image* im) {
    if(!im || !im->pixels || im->w<1 || im->w>640 || im->h<1 || im->h>640) return -1;
    char temp[300];FILE* f=stage(path,temp);if(!f) return -1;
    fprintf(f,"P4\n%d %d\n",im->w,im->h);
    uint8_t row[80];int n=(im->w+7)/8;
    for(int y=0;y<im->h;y++) {memset(row,0,n);for(int x=0;x<im->w;x++) if(im->pixels[y*im->w+x]<128) row[x/8]|=128>>(x%8);fwrite(row,1,n,f);}
    return finish(f,temp,path,1);
}
/* Accept only our bounded exports. Malformed/removable-media files never dictate allocation sizes. */
static int pbm_header(FILE* f,int* w,int* h) {
    char line[64];
    if(!fgets(line,sizeof(line),f) || strcmp(line,"P4\n")) return -1;
    if(!fgets(line,sizeof(line),f) || sscanf(line,"%d %d",w,h)!=2 || *w<1 || *w>640 || *h<1 || *h>640) return -1;
    return 0;
}
int cam_load(const char* path,cam_image* out) {
    if(!path || !out) return -1;
    *out=(cam_image){0};FILE* f=fopen(path,"rb");if(!f) return -1;
    uint8_t hdr[54];size_t n=fread(hdr,1,54,f);rewind(f);
    int ok=0;
    if(n==54 && hdr[0]=='B' && hdr[1]=='M' && get32(hdr+10)==54 && get32(hdr+14)==40 && get32(hdr+18)==640 && get32(hdr+22)==480 && hdr[26]==1 && hdr[27]==0 && hdr[28]==24 && hdr[29]==0 && get32(hdr+30)==0) {
        out->w=640;out->h=480;out->pixels=malloc(640*480);
        if(out->pixels) {uint8_t row[1920];ok=1;fseek(f,54,SEEK_SET);
            for(int y=479;y>=0;y--) {if(fread(row,1,sizeof(row),f)!=sizeof(row)){ok=0;break;}
                for(int x=0;x<640;x++) out->pixels[y*640+x]=luma(row[x*3+2],row[x*3+1],row[x*3]);}
        }
    } else if(pbm_header(f,&out->w,&out->h)==0) {
        out->pixels=malloc((size_t)out->w*out->h);if(out->pixels) {ok=1;int count=(out->w+7)/8;uint8_t row[80];
            for(int y=0;y<out->h;y++) {if(fread(row,1,count,f)!=(size_t)count){ok=0;break;}
                for(int x=0;x<out->w;x++) out->pixels[y*out->w+x]=(row[x/8]&(128>>(x%8)))?0:255;}
        }
    }
    fclose(f);if(ok) return 0;free(out->pixels);*out=(cam_image){0};return -1;
}
int cam_pdf(const char* path,const char* const* pages,int count) {
    if(!pages || count<1 || count>16) return -1;
    char temp[300];FILE* f=stage(path,temp);if(!f) return -1;
    long offsets[51]={0};int ok=1;
    fprintf(f,"%%PDF-1.4\n");offsets[1]=ftell(f);fprintf(f,"1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n");
    offsets[2]=ftell(f);fprintf(f,"2 0 obj << /Type /Pages /Count %d /Kids [",count);
    for(int i=0;i<count;i++) fprintf(f,"%d 0 R ",3+i*3);
    fprintf(f,"] >> endobj\n");
    for(int i=0;i<count && ok;i++) {
        FILE* in=fopen(pages[i],"rb");int w,h;
        if(!in) {ok=0;break;}if(pbm_header(in,&w,&h)) {fclose(in);ok=0;break;}
        int page=3+i*3,img=page+1,content=page+2;
        /* Integer point maths only: ESP-IDF links newlib-nano without %f, so a
         * formatted float would silently emit 0 and produce a blank page. */
        int pw=w>h?842:595,ph=w>h?595:842;
        long dw,dh;
        if((long)(pw-48)*h <= (long)(ph-48)*w) {dw=pw-48;dh=(long)h*(pw-48)/w;}
        else {dh=ph-48;dw=(long)w*(ph-48)/h;}
        if(dw<1) {dw=1;}
        if(dh<1) {dh=1;}
        int ox=(pw-(int)dw)/2,oy=(ph-(int)dh)/2;
        char cmd[160];int len=snprintf(cmd,sizeof(cmd),"q %ld 0 0 %ld %d %d cm /I Do Q\n",dw,dh,ox,oy);
        offsets[page]=ftell(f);fprintf(f,"%d 0 obj << /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << /XObject << /I %d 0 R >> >> /Contents %d 0 R >> endobj\n",page,pw,ph,img,content);
        offsets[img]=ftell(f);int bytes=(w+7)/8*h;
        fprintf(f,"%d 0 obj << /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray /BitsPerComponent 1 /Decode [1 0] /Length %d >> stream\n",img,w,h,bytes);
        uint8_t buf[512];while(bytes>0) {int k=bytes>512?512:bytes;if(fread(buf,1,k,in)!=(size_t)k){ok=0;break;}fwrite(buf,1,k,f);bytes-=k;}fclose(in);
        fprintf(f,"\nendstream endobj\n");offsets[content]=ftell(f);
        fprintf(f,"%d 0 obj << /Length %d >> stream\n%sendstream endobj\n",content,len,cmd);
    }
    long xref=ftell(f);int objects=3+3*count;
    fprintf(f,"xref\n0 %d\n0000000000 65535 f \n",objects);
    for(int i=1;i<objects;i++) fprintf(f,"%010ld 00000 n \n",offsets[i]);
    fprintf(f,"trailer << /Size %d /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n",objects,xref);
    return finish(f,temp,path,ok);
}
