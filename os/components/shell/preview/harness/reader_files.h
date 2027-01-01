/* Read-only book fixtures; all pointer/widget/layout behavior stays production. */
static char reader_book[12000];
static int reader_offset;
static void* reader_file_open(void* host,const char* path,uint32_t flags) {
    (void)host;
    if(flags!=MOS_FILE_READ || (strncmp(path,"books/",6)!=0 && strncmp(path,"user/",5)!=0 && strncmp(path,"sd/",3)!=0))return NULL;
    reader_offset=0;return reader_book;
}
static int32_t reader_file_read(void* host,void* file,void* out,uint32_t bytes) {
    (void)host;(void)file;
    int left=(int)strlen(reader_book)-reader_offset;
    if(left<0)return 0;
    if(bytes>(uint32_t)left)bytes=(uint32_t)left;
    memcpy(out,reader_book+reader_offset,bytes);reader_offset+=(int)bytes;return (int32_t)bytes;
}
static int32_t reader_file_seek(void* host,void* file,int64_t offset,int whence) {
    (void)host;(void)file;
    reader_offset=whence==0?(int)offset:reader_offset+(int)offset;return 0;
}
static int64_t reader_file_size(void* host,void* file) {(void)host;(void)file;return (int64_t)strlen(reader_book);}
static void reader_file_close(void* host,void* file) {(void)host;(void)file;}
static int32_t reader_dir(void* host,const char* path,void* out,uint32_t cap) {
    (void)host;(void)path;
    char json[1024];int n=0;
    n+=snprintf(json+n,sizeof json-(size_t)n,"[");
    for(int i=0;i<10;++i)n+=snprintf(json+n,sizeof json-(size_t)n,
        "%s{\"name\":\"Quiet Page %d.txt\",\"type\":\"file\",\"size\":%d}",i?",":"",i,(int)strlen(reader_book));
    n+=snprintf(json+n,sizeof json-(size_t)n,"]");
    if((uint32_t)n>=cap)return -1;
    memcpy(out,json,(size_t)n+1);return n;
}
static int reader_battery(void* host) {(void)host;return 88;}
static void reader_install_files(struct mos_api* api) {
    const char* line="The room was still. Only the rain on the window and the faint tick of the clock marked the minutes.\n";
    reader_book[0]='\0';
    for(int i=0;i<80;++i)strcat(reader_book,line);
    api->file_open=reader_file_open;api->file_read=reader_file_read;api->file_seek=reader_file_seek;
    api->file_size=reader_file_size;api->file_close=reader_file_close;api->dir_list=reader_dir;
    api->battery_percent=reader_battery;
}
