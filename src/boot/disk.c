// Velocity Boot: the disk it was started from (the one its EFI system partition is on), and starting Linux
// from a KERN partition there.
//
// The partitions are found by their names in the disk's GPT (velocity-layout: KERN-A, ROOT-A, STATE, ...),
// read here from the disk itself, so the firmware needn't know about names. A KERN partition holds a
// kernel and its initramfs as velocity-kernimg writes them (a header, then each); the kernel is started
// through its EFI stub from memory, and the initramfs given to it through LINUX_EFI_INITRD_MEDIA_GUID (a
// LoadFile2 the stub asks), which Linux has looked for first since 5.8.
#include "boot.h"

#define MAX_PARTS 32

static EFI_DISK_IO *dio;
static UINT32 media;
static UINT32 bsize = 512;
static VbPart parts[MAX_PARTS];
static int nparts;

static int read_at(UINT64 off, UINTN n, void *buf) {
    return dio && dio->ReadDisk(dio, media, off, n, buf) == EFI_SUCCESS ? 0 : -1;
}

// the device path without its last node (a partition's: its disk's), in bytes
static UINTN parent_len(EFI_DEVICE_PATH *dp) {
    EFI_DEVICE_PATH *n = dp, *last = NULL;
    while (!IsDevicePathEnd(n)) {
        last = n;
        n = NextDevicePathNode(n);
    }
    return last ? (UINTN)((UINT8 *)last - (UINT8 *)dp) : 0;
}

int disk_open(EFI_HANDLE esp) {
    EFI_DEVICE_PATH *ep = DevicePathFromHandle(esp);
    if (!ep) return -1;
    UINTN want = parent_len(ep);
    if (!want) return -1;
    UINTN n = 0;
    EFI_HANDLE *hs = NULL;
    if (LibLocateHandle(ByProtocol, &BlockIoProtocol, NULL, &n, &hs) != EFI_SUCCESS) return -1;
    for (UINTN i = 0; i < n && !dio; i++) {
        EFI_BLOCK_IO *bio;
        if (BS->HandleProtocol(hs[i], &BlockIoProtocol, (void **)&bio) != EFI_SUCCESS) continue;
        if (bio->Media->LogicalPartition) continue;
        EFI_DEVICE_PATH *dp = DevicePathFromHandle(hs[i]);
        if (!dp || DevicePathSize(dp) != want + sizeof(EFI_DEVICE_PATH) || CompareMem(dp, ep, want) != 0) continue;
        if (BS->HandleProtocol(hs[i], &DiskIoProtocol, (void **)&dio) != EFI_SUCCESS) dio = NULL;
        media = bio->Media->MediaId;
        bsize = bio->Media->BlockSize;
    }
    FreePool(hs);
    if (!dio) return -1;

    // the GPT: its header in the second block, then its entries
    UINT8 h[92];
    if (read_at(bsize, sizeof h, h) != 0 || CompareMem(h, "EFI PART", 8) != 0) return -1;
    UINT64 lba = *(UINT64 *)(h + 72);
    UINT32 count = *(UINT32 *)(h + 80), esz = *(UINT32 *)(h + 84);
    if (esz < 128 || count == 0 || count > 256) return -1;
    UINT8 *e = AllocatePool((UINTN)count * esz);
    if (!e || read_at(lba * bsize, (UINTN)count * esz, e) != 0) return -1;
    static const UINT8 zero[16];
    for (UINT32 i = 0; i < count && nparts < MAX_PARTS; i++) {
        UINT8 *p = e + (UINTN)i * esz;
        if (CompareMem(p, zero, 16) == 0) continue;
        VbPart *v = &parts[nparts++];
        CopyMem(v->guid, p + 16, 16);
        v->first = *(UINT64 *)(p + 32);
        v->last = *(UINT64 *)(p + 40);
        int k;
        for (k = 0; k < 35; k++) {
            UINT16 c = *(UINT16 *)(p + 56 + 2 * k);
            if (!c) break;
            v->name[k] = c < 128 ? (char)c : '?';
        }
        v->name[k] = 0;
    }
    FreePool(e);
    return 0;
}

const VbPart *disk_part(const char *name) {
    for (int i = 0; i < nparts; i++)
        if (vb_streq(parts[i].name, name)) return &parts[i];
    return NULL;
}

// as Linux writes a PARTUUID: the GUID's first three fields are stored little-endian
void disk_partuuid(const VbPart *p, char out[37]) {
    static const char hex[] = "0123456789abcdef";
    static const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        UINT8 b = p->guid[order[i]];
        out[o++] = hex[b >> 4];
        out[o++] = hex[b & 15];
    }
    out[o] = 0;
}

// ---- a KERN partition (velocity-kernimg)
typedef struct {
    UINT64 ko, ks, io, is;
} Kern;

static int kern_header(const VbPart *p, Kern *k) {
    if (!p || !dio) return -1;
    UINT8 h[64];
    if (read_at(p->first * bsize, sizeof h, h) != 0) return -1;
    if (CompareMem(h, "VELOCITY-KERNEL", 16) != 0 || *(UINT64 *)(h + 16) != 1) return -1;
    k->ko = *(UINT64 *)(h + 24);
    k->ks = *(UINT64 *)(h + 32);
    k->io = *(UINT64 *)(h + 40);
    k->is = *(UINT64 *)(h + 48);
    UINT64 size = (p->last - p->first + 1) * bsize;
    if (!k->ks || !k->is || k->ko + k->ks > size || k->io + k->is > size) return -1;
    return 0;
}

int kern_valid(const VbPart *p) {
    Kern k;
    return kern_header(p, &k) == 0;
}

// the initramfs, handed to the kernel's EFI stub when it asks
static EFI_GUID kLoadFile2 = {0x4006c0c1, 0xfcb3, 0x403e, {0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d}};
typedef struct LoadFile2 {
    EFI_STATUS(EFIAPI *LoadFile)(struct LoadFile2 *, EFI_DEVICE_PATH *, BOOLEAN, UINTN *, VOID *);
} LoadFile2;
static struct {   // (LINUX_EFI_INITRD_MEDIA_GUID)
    VENDOR_DEVICE_PATH v;
    EFI_DEVICE_PATH end;
} __attribute__((packed)) initrd_path = {
    {{MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP, {sizeof(VENDOR_DEVICE_PATH), 0}},
     {0x5568e427, 0x68fc, 0x4f3d, {0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68}}},
    {END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, {sizeof(EFI_DEVICE_PATH), 0}},
};
static void *initrd_data;
static UINTN initrd_size;

static EFI_STATUS EFIAPI initrd_load(LoadFile2 *self, EFI_DEVICE_PATH *path, BOOLEAN boot, UINTN *size, VOID *buf) {
    (void)self;
    (void)path;
    if (boot) return EFI_UNSUPPORTED;
    if (!size) return EFI_INVALID_PARAMETER;
    if (!buf || *size < initrd_size) {
        *size = initrd_size;
        return EFI_BUFFER_TOO_SMALL;
    }
    CopyMem(buf, initrd_data, initrd_size);
    *size = initrd_size;
    return EFI_SUCCESS;
}
static LoadFile2 initrd_lf = {initrd_load};

static void *read_pages(UINT64 off, UINT64 n, EFI_PHYSICAL_ADDRESS *at) {
    *at = 0;
    if (BS->AllocatePages(AllocateAnyPages, EfiLoaderData, EFI_SIZE_TO_PAGES(n), at) != EFI_SUCCESS) return NULL;
    void *p = (void *)(UINTN)*at;
    if (read_at(off, (UINTN)n, p) != 0) {
        BS->FreePages(*at, EFI_SIZE_TO_PAGES(n));
        *at = 0;
        return NULL;
    }
    return p;
}

EFI_STATUS kern_start(EFI_HANDLE self, const VbPart *p, CHAR16 *opts, UINTN opts_size) {
    Kern k;
    if (kern_header(p, &k) != 0) return EFI_NOT_FOUND;
    UINT64 base = p->first * bsize;
    EFI_PHYSICAL_ADDRESS ka, ia;
    void *kernel = read_pages(base + k.ko, k.ks, &ka);
    if (!kernel) return EFI_DEVICE_ERROR;
    initrd_data = read_pages(base + k.io, k.is, &ia);
    if (!initrd_data) {
        BS->FreePages(ka, EFI_SIZE_TO_PAGES(k.ks));
        return EFI_DEVICE_ERROR;
    }
    initrd_size = (UINTN)k.is;
    EFI_HANDLE h = NULL;
    EFI_STATUS st = BS->InstallProtocolInterface(&h, &DevicePathProtocol, EFI_NATIVE_INTERFACE, &initrd_path);
    if (st == EFI_SUCCESS) st = BS->InstallProtocolInterface(&h, &kLoadFile2, EFI_NATIVE_INTERFACE, &initrd_lf);
    EFI_HANDLE img = NULL;
    if (st == EFI_SUCCESS) st = BS->LoadImage(FALSE, self, NULL, kernel, (UINTN)k.ks, &img);
    BS->FreePages(ka, EFI_SIZE_TO_PAGES(k.ks));   // (LoadImage made its own copy)
    if (st == EFI_SUCCESS) {
        EFI_LOADED_IMAGE *li;
        st = BS->HandleProtocol(img, &LoadedImageProtocol, (void **)&li);
        if (st == EFI_SUCCESS) {
            li->LoadOptions = opts;
            li->LoadOptionsSize = (UINT32)opts_size;
            st = BS->StartImage(img, NULL, NULL);
        }
    }
    // (here only when it couldn't be started)
    if (h) {
        BS->UninstallProtocolInterface(h, &kLoadFile2, &initrd_lf);
        BS->UninstallProtocolInterface(h, &DevicePathProtocol, &initrd_path);
    }
    BS->FreePages(ia, EFI_SIZE_TO_PAGES(k.is));
    initrd_data = NULL;
    return st;
}
