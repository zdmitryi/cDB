#include "pager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct sys_handle {
    HANDLE file;
    HANDLE map;
    void *view;
};

static void *sys_open_file(const char *path, size_t *size) {
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) {
        CloseHandle(h);
        return NULL;
    }
    *size = (size_t)sz.QuadPart;
    sys_handle *sh = malloc(sizeof(sys_handle));
    if (!sh) {
        CloseHandle(h);
        return NULL;
    }
    sh->file = h;
    sh->map = NULL;
    sh->view = NULL;
    return sh;
}

static int sys_map_file(sys_handle *sh, size_t mapped_size, uint8_t **base) {
    HANDLE map = CreateFileMapping(sh->file, NULL, PAGE_READWRITE, 0,
                                   (DWORD)mapped_size, NULL);
    if (!map) return -1;
    void *view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, mapped_size);
    if (!view) {
        CloseHandle(map);
        return -1;
    }
    sh->map = map;
    sh->view = view;
    *base = (uint8_t *)view;
    return 0;
}

static void sys_unmap_file(sys_handle *sh) {
    if (sh->view) {
        UnmapViewOfFile(sh->view);
        sh->view = NULL;
    }
    if (sh->map) {
        CloseHandle(sh->map);
        sh->map = NULL;
    }
}

static int sys_extend_file(sys_handle *sh, size_t new_size) {
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)new_size;
    if (!SetFilePointerEx(sh->file, pos, NULL, FILE_BEGIN)) return -1;
    if (!SetEndOfFile(sh->file)) return -1;
    return 0;
}

static int sys_sync_file(sys_handle *sh, size_t len) {
    (void)len;
    if (!FlushViewOfFile(sh->view, 0)) return -1;
    if (!FlushFileBuffers(sh->file)) return -1;
    return 0;
}

static void sys_close_file(sys_handle *sh) {
    CloseHandle(sh->file);
    free(sh);
}

#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>

struct sys_handle {
    int fd;
    void *map;
    size_t mapped;
};

static void *sys_open_file(const char *path, size_t *size) {
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        close(fd);
        return NULL;
    }
    *size = (size_t)st.st_size;
    sys_handle *sh = malloc(sizeof(sys_handle));
    if (!sh) {
        close(fd);
        return NULL;
    }
    sh->fd = fd;
    sh->map = NULL;
    sh->mapped = 0;
    return sh;
}

static int sys_map_file(sys_handle *sh, size_t mapped_size, uint8_t **base) {
    void *m = mmap(NULL, mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   sh->fd, 0);
    if (m == MAP_FAILED) return -1;
    sh->map = m;
    sh->mapped = mapped_size;
    *base = (uint8_t *)m;
    return 0;
}

static void sys_unmap_file(sys_handle *sh) {
    if (sh->map) {
        munmap(sh->map, sh->mapped);
        sh->map = NULL;
        sh->mapped = 0;
    }
}

static int sys_extend_file(sys_handle *sh, size_t new_size) {
    return ftruncate(sh->fd, (off_t)new_size) == 0 ? 0 : -1;
}

static int sys_sync_file(sys_handle *sh, size_t len) {
    if (msync(sh->map, len, MS_SYNC) < 0) return -1;
    return 0;
}

static void sys_close_file(sys_handle *sh) {
    close(sh->fd);
    free(sh);
}

#endif

#define PAGER_GROW_BYTES ((size_t)10 * 1024 * 1024)

static size_t round_up_grow(size_t n) {
    size_t chunks = (n + PAGER_GROW_BYTES - 1) / PAGER_GROW_BYTES;
    if (chunks == 0) chunks = 1;
    return chunks * PAGER_GROW_BYTES;
}

pager *pager_open(const char *path) {
    pager *p = calloc(1, sizeof(pager));
    if (!p) return NULL;
    snprintf(p->path, sizeof(p->path), "%s", path);

    size_t file_size = 0;
    sys_handle *sh = sys_open_file(path, &file_size);
    if (!sh) {
        free(p);
        return NULL;
    }

    p->sys = sh;
    size_t mapped = round_up_grow(file_size ? file_size : PAGE_SIZE);
    if (sys_extend_file(sh, mapped) < 0) goto fail;
    if (sys_map_file(sh, mapped, &p->base) < 0) goto fail;
    p->mapped_size = mapped;
    p->file_size = mapped;
    p->page_count = (uint32_t)(p->file_size / PAGE_SIZE);

    if (file_size < PAGE_SIZE) {
        page0_header hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = CDB_MAGIC;
        hdr.version = CDB_VERSION;
        hdr.page_size = PAGE_SIZE;
        hdr.used_pages = 1;
        hdr.first_doc_page = INVALID_PAGE;
        hdr.last_doc_page = INVALID_PAGE;
        hdr.doc_count = 0;
        hdr.next_doc_id = 1;
        for (int i = 0; i < CDB_MAX_INDEXES; i++) {
            hdr.indexes[i].field[0] = '\0';
            hdr.indexes[i].root = INVALID_PAGE;
            hdr.indexes[i].enabled = 0;
        }
        memcpy(p->base, &hdr, sizeof(hdr));
    } else {
        page0_header hdr;
        memcpy(&hdr, p->base, sizeof(hdr));
        if (hdr.magic != CDB_MAGIC || hdr.page_size != PAGE_SIZE) goto fail;
        if (hdr.version != CDB_VERSION) {
            fprintf(stderr, "incompatible database format (version %u, expected %u)\n",
                    hdr.version, CDB_VERSION);
            goto fail;
        }
        if (hdr.next_doc_id == 0) {
            hdr.next_doc_id = 1;
            memcpy(p->base, &hdr, sizeof(hdr));
        }
        if (hdr.used_pages == 0 || hdr.used_pages > p->page_count) {
            hdr.used_pages = 1;
            memcpy(p->base, &hdr, sizeof(hdr));
        }
    }

    p->direct_reads = 0;
    p->flushes = 0;
    return p;

fail:
    sys_unmap_file(sh);
    sys_close_file(sh);
    free(p);
    return NULL;
}

static int pager_remap(pager *p, size_t new_mapped) {
    sys_handle *sh = p->sys;
    sys_unmap_file(sh);
    if (sys_extend_file(sh, new_mapped) < 0) return -1;
    if (sys_map_file(sh, new_mapped, &p->base) < 0) return -1;
    p->mapped_size = new_mapped;
    return 0;
}

static int pager_ensure_size(pager *p, size_t need_bytes) {
    if (need_bytes <= p->file_size) return 0;
    if (need_bytes <= p->mapped_size) {
        if (sys_extend_file(p->sys, p->mapped_size) < 0) return -1;
        p->file_size = p->mapped_size;
    } else {
        size_t new_mapped = round_up_grow(need_bytes);
        if (pager_remap(p, new_mapped) < 0) return -1;
        p->file_size = new_mapped;
    }
    p->page_count = (uint32_t)(p->file_size / PAGE_SIZE);
    return 0;
}

uint8_t *pager_get_page(pager *p, page_id num) {
    if (!p || !p->base) return NULL;
    size_t need = ((size_t)num + 1) * PAGE_SIZE;
    if (pager_ensure_size(p, need) < 0) return NULL;
    p->direct_reads++;
    return p->base + (size_t)num * PAGE_SIZE;
}

void pager_flush(pager *p) {
    if (!p || !p->base) return;
    if (sys_sync_file(p->sys, p->mapped_size) < 0) return;
    p->flushes++;
}

page_id pager_alloc_page(pager *p) {    if (!p || !p->base) return INVALID_PAGE;
    page0_header *hdr = (page0_header *)p->base;
    page_id id = hdr->used_pages;
    size_t need = ((size_t)id + 1) * PAGE_SIZE;
    if (pager_ensure_size(p, need) < 0) return INVALID_PAGE;
    hdr = (page0_header *)p->base;
    memset(p->base + (size_t)id * PAGE_SIZE, 0, PAGE_SIZE);
    hdr->used_pages = id + 1;
    return id;
}

uint32_t pager_used_pages(pager *p) {
    if (!p || !p->base) return 0;
    return ((page0_header *)p->base)->used_pages;
}

void pager_close(pager *p) {
    if (!p) return;
    sys_unmap_file(p->sys);
    sys_close_file(p->sys);
    free(p);
}
