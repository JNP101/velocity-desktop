// Velocity Boot: /velocity/grubenv, GRUB's environment block. 1024 bytes exactly, "# GRUB Environment Block"
// on the first line, then key=value lines (a backslash before a backslash or a line break: those are part of
// the value), and '#' to fill the rest. It is written over in place, never made longer, as GRUB does: a FAT
// file system then has nothing to allocate, so a start cut off while writing loses at most this one change.
#include "boot.h"

#define ENV_SIZE 1024
#define ENV_MAX 64
static const char kHeader[] = "# GRUB Environment Block\n";

typedef struct {
    char key[64];
    char value[512];
} Var;
static Var vars[ENV_MAX];
static int nvars;
static int dirty;
static EFI_FILE_HANDLE file;

int vb_strlen(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}
int vb_streq(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}
int vb_startswith(const char *s, const char *p) {
    while (*p)
        if (*s++ != *p++) return 0;
    return 1;
}
void vb_strlcpy(char *d, const char *s, int size) {
    int i = 0;
    for (; i + 1 < size && s[i]; i++) d[i] = s[i];
    if (size > 0) d[i] = 0;
}
void vb_strlcat(char *d, const char *s, int size) {
    int n = vb_strlen(d);
    if (n < size) vb_strlcpy(d + n, s, size - n);
}

int env_load(EFI_FILE_HANDLE root) {
    static char buf[ENV_SIZE + 1];
    nvars = 0;
    if (root->Open(root, &file, L"\\velocity\\grubenv", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) != EFI_SUCCESS &&
        root->Open(root, &file, L"\\velocity\\grubenv", EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) {
        file = NULL;
        return -1;
    }
    UINTN n = ENV_SIZE;
    if (file->Read(file, &n, buf) != EFI_SUCCESS || n != ENV_SIZE || !vb_startswith(buf, kHeader)) return -1;
    buf[ENV_SIZE] = 0;
    int i = sizeof kHeader - 1;
    while (i < ENV_SIZE && nvars < ENV_MAX) {
        if (buf[i] == '#') {   // a comment, or the filling
            while (i < ENV_SIZE && buf[i] != '\n') i++;
            i++;
            continue;
        }
        Var *v = &vars[nvars];
        int k = 0;
        while (i < ENV_SIZE && buf[i] != '=' && buf[i] != '\n') {
            if (k + 1 < (int)sizeof v->key) v->key[k++] = buf[i];
            i++;
        }
        v->key[k] = 0;
        if (i >= ENV_SIZE || buf[i] != '=') {
            i++;
            continue;
        }
        i++;
        int j = 0;
        while (i < ENV_SIZE && buf[i] != '\n') {
            char c = buf[i];
            if (c == '\\' && i + 1 < ENV_SIZE) c = buf[++i];
            if (j + 1 < (int)sizeof v->value) v->value[j++] = c;
            i++;
        }
        v->value[j] = 0;
        i++;
        if (k) nvars++;
    }
    return 0;
}

const char *env_get(const char *key) {
    for (int i = 0; i < nvars; i++)
        if (vb_streq(vars[i].key, key)) return vars[i].value;
    return "";
}

void env_set(const char *key, const char *value) {
    for (int i = 0; i < nvars; i++)
        if (vb_streq(vars[i].key, key)) {
            if (vb_streq(vars[i].value, value)) return;
            if (!*value) {
                for (int j = i; j + 1 < nvars; j++) vars[j] = vars[j + 1];
                nvars--;
            } else {
                vb_strlcpy(vars[i].value, value, sizeof vars[i].value);
            }
            dirty = 1;
            return;
        }
    if (!*value || nvars >= ENV_MAX) return;
    vb_strlcpy(vars[nvars].key, key, sizeof vars[nvars].key);
    vb_strlcpy(vars[nvars].value, value, sizeof vars[nvars].value);
    nvars++;
    dirty = 1;
}

int env_save(void) {
    static char buf[ENV_SIZE];
    if (!dirty) return 0;
    if (!file) return -1;
    int n = 0;
    for (const char *p = kHeader; *p; p++) buf[n++] = *p;
    for (int i = 0; i < nvars; i++) {
        for (const char *p = vars[i].key; *p; p++)
            if (n < ENV_SIZE) buf[n++] = *p;
        if (n < ENV_SIZE) buf[n++] = '=';
        for (const char *p = vars[i].value; *p; p++) {
            if ((*p == '\\' || *p == '\n') && n < ENV_SIZE) buf[n++] = '\\';
            if (n < ENV_SIZE) buf[n++] = *p;
        }
        if (n < ENV_SIZE) buf[n++] = '\n';
        if (n >= ENV_SIZE) return -1;   // (too much: left as it was)
    }
    while (n < ENV_SIZE) buf[n++] = '#';
    UINTN len = ENV_SIZE;
    if (file->SetPosition(file, 0) != EFI_SUCCESS || file->Write(file, &len, buf) != EFI_SUCCESS || len != ENV_SIZE)
        return -1;
    file->Flush(file);
    dirty = 0;
    return 0;
}
