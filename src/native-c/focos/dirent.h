#ifndef AM_FOCOS_DIRENT_H
#define AM_FOCOS_DIRENT_H
#include <sys/types.h>
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define DT_LNK 10
struct dirent { unsigned char d_type; char d_name[32]; };
typedef struct am_focos_dir DIR;
DIR *opendir(const char *);
struct dirent *readdir(DIR *);
int closedir(DIR *);
#endif
