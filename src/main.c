#include <stdio.h>
#include <string.h>
#include "pager.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: cdb <command>\n");
        return 1;
    }
    if (strcmp(argv[1], "test-pager") == 0) {
        pager *p = pager_open("cdb_test.db");
        if (!p) {
            printf("pager_open failed\n");
            return 1;
        }
        uint8_t *page = pager_get_page(p, 5);
        if (!page) {
            printf("pager_get_page failed\n");
            return 1;
        }
        const char *msg = "hello from page 5";
        memcpy(page, msg, strlen(msg) + 1);
        pager_flush(p);
        pager_close(p);

        p = pager_open("cdb_test.db");
        if (!p) {
            printf("reopen failed\n");
            return 1;
        }
        page = pager_get_page(p, 5);
        printf("page 5 says: %s\n", (char *)page);
        printf("pages: %u\n", p->page_count);
        pager_close(p);
        remove("cdb_test.db");
        return 0;
    }
    printf("unknown command\n");
    return 1;
}
