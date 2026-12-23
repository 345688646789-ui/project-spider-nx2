// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_file.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct { uint8_t stat[121]; char path[128]; } guest;
static int32_t error;
static int32_t *errno_slot(void) { return &error; }

int main(void)
{
    char root[] = "/tmp/bb-stat-XXXXXX";
    assert(mkdtemp(root));
    char path[512];
    snprintf(path,sizeof(path),"%s/asset.bin",root);
    FILE *f = fopen(path,"wb");
    assert(f && fwrite("game",1,4,f) == 4 && fclose(f) == 0);
    BbSwitchFile files;
    assert(bb_switch_file_init(&files, root, root, NULL, NULL) == 0);
    files.guest_base = (uintptr_t)&guest;
    files.guest_size = sizeof(guest);
    files.errno_slot = errno_slot;
    int64_t (*stat_call)(const char *,void *) =
        (void *)bb_switch_file_resolve("E6ao34wPw+U#I#J", 0, &files);
    int64_t (*fstat_call)(int,void *) = (void *)bb_switch_file_resolve("mqQMh1zPPT8#p#J",0,&files);
    int64_t (*open_call)(const char *,int,int) = (void *)bb_switch_file_resolve("1G3lF1Gg1k8#p#J",0,&files);
    int64_t (*close_call)(int) = (void *)bb_switch_file_resolve("UK2Tl2DWUns#p#J",0,&files);
    assert(stat_call && fstat_call && open_call && close_call);
    strcpy(guest.path, "/app0/asset.bin");
    uint8_t *out = guest.stat + 1;
    assert(stat_call(guest.path,out) == 0);
    int64_t size = 0; memcpy(&size,out+72,sizeof(size)); assert(size == 4);
    int fd = (int)open_call(guest.path,0,0);
    assert(fd >= 0 && fstat_call(fd,out) == 0 && close_call(fd) == 0);
    assert(fstat_call(fd,out) == -1 && error == 9);
    strcpy(guest.path, "../asset.bin");
    assert(stat_call(guest.path,out) == -1 && error == 13);
    strcpy(guest.path, "absent");
    assert(stat_call(guest.path,out) == -1 && error == 2);
    assert(stat_call(guest.path, guest.path+120) == -1 && error == 14);
    guest.path[127] = 'x';
    assert(stat_call(guest.path+127,out) == -1 && error == 14);
    int64_t (*write_call)(int,const void *,uint64_t) =
        (void *)bb_switch_file_resolve("FxVZqBAA7ks#p#J",0,&files);
    strcpy(guest.path, "/data/cache.bin");
    fd = (int)open_call(guest.path,0x602,0600);
    assert(fd >= 0 && write_call(fd,guest.path,4) == 4 && close_call(fd) == 0);
    assert(stat_call(guest.path,out) == 0);
    memcpy(&size,out+72,sizeof(size)); assert(size == 4);
    fd = (int)open_call(guest.path,0,0);
    assert(fd >= 0 && write_call(fd,guest.path,1) == -1 && error == 9 && close_call(fd) == 0);
    strcpy(guest.path, "/app0/asset.bin");
    assert(open_call(guest.path,0x602,0600) == (int32_t)0x8002001e);
    char cache[512], data[512];
    snprintf(cache,sizeof(cache),"%s/data/cache.bin",root);
    snprintf(data,sizeof(data),"%s/data",root);
    assert(unlink(cache) == 0 && symlink(path,cache) == 0);
    strcpy(guest.path, "/data/cache.bin");
    assert(open_call(guest.path,0x602,0600) < 0);
    assert(unlink(cache) == 0 && rmdir(data) == 0);
    bb_switch_file_exit(&files);
    assert(unlink(path) == 0 && rmdir(root) == 0);
}
