#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct {
    char **names;
    size_t count;
} Pvz2ApkList;

static void pvz2_apk_list_free(Pvz2ApkList *list) {
    for (size_t i=0; i<list->count; ++i) free(list->names[i]);
    free(list->names);
    *list=(Pvz2ApkList){0};
}

static int pvz2_apk_compare(const void *a, const void *b) {
    const char *left=*(char *const *)a, *right=*(char *const *)b;
    const int folded=strcasecmp(left,right);
    return folded ? folded : strcmp(left,right);
}

static int pvz2_apk_scan(const char *folder, Pvz2ApkList *list) {
    DIR *dir=opendir(folder);
    if (!dir) return 0;
    size_t capacity=0;
    for (;;) {
        errno=0;
        const struct dirent *entry=readdir(dir);
        if (!entry) {
            if (errno) goto failed;
            break;
        }
        const char *name=entry->d_name;
        const size_t length=strlen(name);
        if (length<=4 || strcasecmp(name+length-4,".apk")) continue;
        char path[1024];
        const int n=snprintf(path,sizeof(path),"%s/%s",folder,name);
        struct stat st;
        if (n<0 || (size_t)n>=sizeof(path) || stat(path,&st) || !S_ISREG(st.st_mode)) continue;
        if (list->count==capacity) {
            if (capacity>SIZE_MAX/2/sizeof(*list->names)) goto failed;
            capacity=capacity ? 2*capacity : 16;
            char **names=realloc(list->names,capacity*sizeof(*names));
            if (!names) goto failed;
            list->names=names;
        }
        char *copy=strdup(name);
        if (!copy) goto failed;
        list->names[list->count++]=copy;
    }
    closedir(dir);
    if (list->count>1) qsort(list->names,list->count,sizeof(*list->names),pvz2_apk_compare);
    return 1;
failed:
    closedir(dir);
    pvz2_apk_list_free(list);
    return 0;
}
