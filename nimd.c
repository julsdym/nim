#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include "network.h"
#include "pbuf.h"

#define MAXNAME 72
#define BUFLEN 512

static int read_n_bytes(int fd, void *buf, size_t n) {
    size_t got = 0;
    char *b = buf;
    while (got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        got += r;
    }
    return (int)got;
}

static int send_msg(int fd, const char *type, const char *fields) {
    char middle[BUFLEN];
    if (fields) snprintf(middle, sizeof(middle), "%s|%s", type, fields);
    else snprintf(middle, sizeof(middle), "%s|", type);
    size_t middle_len = strlen(middle);
    if (middle[middle_len-1] != '|') {
        if (middle_len + 1 >= sizeof(middle)) return -1;
        middle[middle_len] = '|';
        middle[middle_len+1] = '\0';
        middle_len++;
    }
    if (middle_len > 104) return -1;
    char out[BUFLEN];
    int out_len = snprintf(out, sizeof(out), "0|%02zu|%s", middle_len, middle);
    if (out_len >= (int)sizeof(out)) return -1;
    ssize_t w = write(fd, out, out_len);
    return w == out_len ? 0 : -1;
}

struct ngp_msg {
    char type[5];
    char **fields;
    int nfields;
};

static void free_ngp(struct ngp_msg *m) {
    if (!m) return;
    for (int i = 0; i < m->nfields; i++) free(m->fields[i]);
    free(m->fields);
    free(m);
}

static struct ngp_msg *recv_ngp(int fd) {
    char hdr[6] = {0};
    int got = 0;
    while (got < 5) {
        ssize_t r = read(fd, hdr + got, 5 - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return NULL;
        }
        if (r == 0) return NULL;
        got += r;
    }

    if (hdr[0] != '0' || hdr[1] != '|' || hdr[4] != '|') {
        return NULL;
    }
    if (!(hdr[2] >= '0' && hdr[2] <= '9' && hdr[3] >= '0' && hdr[3] <= '9')) {
        return NULL;
    }
    int len = (hdr[2]-'0')*10 + (hdr[3]-'0');
    if (len < 5) return NULL;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    int r = read_n_bytes(fd, buf, len);
    if (r != len) { free(buf); return NULL; }
    buf[len] = '\0';
    if (buf[len-1] != '|') { free(buf); return NULL; }
    char type[5];
    memcpy(type, buf, 4);
    type[4] = '\0';
    char *p = buf + 5;
    char **fields = NULL;
    int nfields = 0;
    char *start = p;
    for (char *q = p; q < buf + len; q++) {
        if (*q == '|') {
            int flen = q - start;
            char *f = malloc(flen + 1);
            if (!f) { free(buf); for (int i=0;i<nfields;i++) free(fields[i]); free(fields); return NULL; }
            memcpy(f, start, flen);
            f[flen] = '\0';
            fields = realloc(fields, sizeof(char*) * (nfields+1));
            fields[nfields++] = f;
            start = q + 1;
        }
    }
    struct ngp_msg *m = malloc(sizeof(*m));
    strcpy(m->type, type);
    m->fields = fields;
    m->nfields = nfields;
    free(buf);
    return m;
}

static void board_to_str(int piles[5], char *out, size_t outsz) {
    snprintf(out, outsz, "%d %d %d %d %d", piles[0],piles[1],piles[2],piles[3],piles[4]);
}

static int board_empty(int piles[5]) {
    for (int i=0;i<5;i++) if (piles[i] != 0) return 0;
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return EXIT_FAILURE;
    }

    int listen_sock = open_listener(argv[1], 10);
    if (listen_sock < 0) {
        fprintf(stderr, "Failed to open listener on %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    printf("nimd listening on %s\n", argv[1]);

    for (;;) {
        printf("Waiting for player 1...\n");
        int c1 = accept(listen_sock, NULL, NULL);
        if (c1 < 0) { perror("accept"); break; }
        printf("Player 1 connected (fd=%d)\n", c1);

        struct ngp_msg *m = recv_ngp(c1);
        if (!m || strcmp(m->type, "OPEN") != 0 || m->nfields < 1) {
            send_msg(c1, "FAIL", "10 Invalid|");
            close(c1); if (m) free_ngp(m); continue;
        }
        char *name1 = strdup(m->fields[0]);
        free_ngp(m);
        if (!name1 || strlen(name1) > MAXNAME) {
            send_msg(c1, "FAIL", "21 Long Name|");
            close(c1); free(name1); continue;
        }
        send_msg(c1, "WAIT", "");
        printf("Player 1 is '%s'\n", name1);

        printf("Waiting for player 2...\n");
        int c2 = accept(listen_sock, NULL, NULL);
        if (c2 < 0) { perror("accept"); close(c1); break; }
        printf("Player 2 connected (fd=%d)\n", c2);

        m = recv_ngp(c2);
        if (!m || strcmp(m->type, "OPEN") != 0 || m->nfields < 1) {
            send_msg(c2, "FAIL", "10 Invalid|");
            close(c2); if (m) free_ngp(m); close(c1); free(name1); continue;
        }
        char *name2 = strdup(m->fields[0]);
        free_ngp(m);
        if (!name2 || strlen(name2) > MAXNAME) {
            send_msg(c2, "FAIL", "21 Long Name|");
            close(c2); free(name2); close(c1); free(name1); continue;
        }
        send_msg(c2, "WAIT", "");
        printf("Player 2 is '%s'\n", name2);

        char fields1[128], fields2[128];
        snprintf(fields1, sizeof(fields1), "1|%s|", name2);
        snprintf(fields2, sizeof(fields2), "2|%s|", name1);
        send_msg(c1, "NAME", fields1);
        send_msg(c2, "NAME", fields2);

        int piles[5] = {1,3,5,7,9};
        int turn = 1;
        int game_over = 0;
        while (!game_over) {
            char boardstr[64];
            board_to_str(piles, boardstr, sizeof(boardstr));
            char playfields[128];
            snprintf(playfields, sizeof(playfields), "%d|%s|", turn, boardstr);
            send_msg(c1, "PLAY", playfields);
            send_msg(c2, "PLAY", playfields);

            int curfd = (turn == 1) ? c1 : c2;
            int otherfd = (turn == 1) ? c2 : c1;
            struct ngp_msg *mm = recv_ngp(curfd);
            if (!mm) {
                char final[128], overfields[128];
                board_to_str(piles, final, sizeof(final));
                snprintf(overfields, sizeof(overfields), "%d|%s|Forfeit|", (turn==1)?2:1, final);
                send_msg(otherfd, "OVER", overfields);
                close(curfd); close(otherfd); game_over = 1; break;
            }
            if (strcmp(mm->type, "MOVE") != 0 || mm->nfields < 2) {
                send_msg(curfd, "FAIL", "10 Invalid|");
                free_ngp(mm); close(c1); close(c2); free(name1); free(name2); game_over = 1; break;
            }
            int pile = atoi(mm->fields[0]);
            int qty = atoi(mm->fields[1]);
            free_ngp(mm);
            if (pile < 1 || pile > 5) {
                send_msg(curfd, "FAIL", "32 Pile Index|");
                close(c1); close(c2); free(name1); free(name2); game_over = 1; break;
            }
            if (qty < 1 || qty > piles[pile-1]) {
                send_msg(curfd, "FAIL", "33 Quantity|");
                close(c1); close(c2); free(name1); free(name2); game_over = 1; break;
            }
            piles[pile-1] -= qty;
            printf("Player %d (%s) removed %d from pile %d\n", turn, (turn==1)?name1:name2, qty, pile);

            if (board_empty(piles)) {
                char final[128], overfields[128];
                board_to_str(piles, final, sizeof(final));
                snprintf(overfields, sizeof(overfields), "%d|%s||", turn, final);
                send_msg(c1, "OVER", overfields);
                send_msg(c2, "OVER", overfields);
                close(c1); close(c2); free(name1); free(name2); game_over = 1; break;
            }
            turn = (turn == 1) ? 2 : 1;
        }
    }

    close(listen_sock);
    return EXIT_SUCCESS;
}
