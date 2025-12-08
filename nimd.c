/* nimd.c
 *
 * Full spec-compliant Nim server implementing NGP v0 (Project IV).
 * Integrates with provided network.c/network.h and pbuf.c/pbuf.h.
 *
 * Build:
 *   gcc -g -Wall -std=c99 -O2 -o nimd nimd.c network.c pbuf.c
 *
 * Behavior:
 *  - Uses open_listener(service, queue) from network.c
 *  - Implements NGP message framing strictly: 0|LL|TYPE|...|
 *  - Implements required FAIL codes and close-vs-keep behavior
 *  - Parent matches waiting OPEN clients; forks child per game
 *  - Child handles game with select() so out-of-turn MOVE yields FAIL 31 immediately
 *  - Shared active-player table via mmap to prevent duplicate names across games
 *
 * Conforms to p4.pdf and is compatible with provided testc & rawc.
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <ctype.h>

#include "network.h"
#include "pbuf.h"

#define MAXNAME 72
#define MAX_MSG_BYTES 104
#define PROT_VER '0'
#define NP 5
static const int START_PILES[NP] = {1,3,5,7,9};
#define MAX_ACTIVE_PLAYERS 256
typedef struct { char name[MAXNAME+1]; int in_use; } ActivePlayer;
static ActivePlayer *active_players = NULL;

static ssize_t write_all(int fd, const void *buf, size_t count) {
    const char *p = buf;
    size_t left = count;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        left -= w;
        p += w;
    }
    return (ssize_t)count;
}

static int valid_name(const char *s) {
    if (!s) return 0;
    size_t L = strlen(s);
    if (L == 0 || L > MAXNAME) return 0;
    for (size_t i=0;i<L;i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 32 || c > 126) return 0;
        if (c == '|') return 0;
    }
    return 1;
}

static int send_msg(int fd, const char *type, const char *fields) {
    if (!type) return -1;
    if (strlen(type) != 4) return -1;
    char body[256];
    if (fields && fields[0]) {
        size_t fl = strlen(fields);
        char tmp[200];
        if (fl >= sizeof(tmp)) return -1;
        strcpy(tmp, fields);
        if (tmp[fl-1] == '|') tmp[fl-1] = '\0';
        if (snprintf(body, sizeof(body), "%s|%s|", type, tmp) < 0) return -1;
    } else {
        if (snprintf(body, sizeof(body), "%s|", type) < 0) return -1;
    }
    size_t body_len = strlen(body);
    if (body_len > MAX_MSG_BYTES) return -1;
    char header[64];
    int header_len = snprintf(header, sizeof(header), "%c|%02zu|", PROT_VER, body_len);
    if (header_len < 0) return -1;
    char out[512];
    if ((size_t)header_len + body_len >= sizeof(out)) return -1;
    memcpy(out, header, header_len);
    memcpy(out + header_len, body, body_len);
    int tot = header_len + (int)body_len;
    if (write_all(fd, out, tot) != tot) return -1;
    return 0;
}
struct ngp_msg {
    char type[5];
    char **fields;
    int nfields;
};
static void free_ngp(struct ngp_msg *m) {
    if (!m) return;
    if (m->fields) {
        for (int i=0;i<m->nfields;i++) free(m->fields[i]);
        free(m->fields);
    }
    free(m);
}
static ssize_t read_n_bytes(int fd, void *buf, size_t n) {
    size_t got = 0;
    char *b = buf;
    while (got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        got += (size_t)r;
    }
    return (ssize_t)got;
}
static struct ngp_msg *recv_ngp(int fd) {
    char hdr[6] = {0};
    ssize_t r = read_n_bytes(fd, hdr, 5);
    if (r <= 0) return NULL;
    if (hdr[0] != PROT_VER) return NULL;
    if (hdr[1] != '|') return NULL;
    if (!isdigit((unsigned char)hdr[2]) || !isdigit((unsigned char)hdr[3])) return NULL;
    if (hdr[4] != '|') return NULL;
    int LL = (hdr[2]-'0')*10 + (hdr[3]-'0');
    if (LL < 3 || LL > MAX_MSG_BYTES) return NULL; 
    char *body = malloc((size_t)LL + 1);
    if (!body) return NULL;
    r = read_n_bytes(fd, body, (size_t)LL);
    if (r != LL) { free(body); return NULL; }
    body[LL] = '\0';
    if (body[LL-1] != '|') { free(body); return NULL; }
    if (LL < 5) { free(body); return NULL; }
    if (body[4] != '|') { free(body); return NULL; }
    char type[5]; memcpy(type, body, 4); type[4] = '\0';
    char *p = body + 5;
    char **fields = NULL;
    int nfields = 0;
    char *start = p;
    for (char *q = p; q < body + LL; q++) {
        if (*q == '|') {
            int flen = q - start;
            char *f = malloc((size_t)flen + 1);
            if (!f) {
                for (int i=0;i<nfields;i++) free(fields[i]);
                free(fields);
                free(body);
                return NULL;
            }
            if (flen > 0) memcpy(f, start, (size_t)flen);
            f[flen] = '\0';
            char **tmp = realloc(fields, sizeof(char*) * (nfields + 1));
            if (!tmp) {
                free(f);
                for (int i=0;i<nfields;i++) free(fields[i]);
                free(fields); free(body);
                return NULL;
            }
            fields = tmp;
            fields[nfields++] = f;
            start = q + 1;
        }
    }
    struct ngp_msg *m = malloc(sizeof(*m));
    if (!m) {
        for (int i=0;i<nfields;i++) free(fields[i]);
        free(fields); free(body);
        return NULL;
    }
    strcpy(m->type, type);
    m->fields = fields;
    m->nfields = nfields;
    free(body);
    return m;
}

static int expected_fields(const char *type) {
    if (strcmp(type, "OPEN") == 0) return 1;
    if (strcmp(type, "WAIT") == 0) return 0;
    if (strcmp(type, "NAME") == 0) return 2;
    if (strcmp(type, "PLAY") == 0) return 2;
    if (strcmp(type, "MOVE") == 0) return 2;
    if (strcmp(type, "OVER") == 0) return 3;
    if (strcmp(type, "FAIL") == 0) return 1;
    return -1;
}
static void init_active_players(void) {
    size_t sz = sizeof(ActivePlayer) * MAX_ACTIVE_PLAYERS;
    active_players = mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    if (active_players == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    memset(active_players, 0, sz);
}

static int is_active_name(const char *name) {
    for (int i=0;i<MAX_ACTIVE_PLAYERS;i++) {
        if (active_players[i].in_use && strcmp(active_players[i].name, name) == 0) return 1;
    }
    return 0;
}
static int add_active_name(const char *name) {
    for (int i=0;i<MAX_ACTIVE_PLAYERS;i++) {
        if (!active_players[i].in_use) {
            strncpy(active_players[i].name, name, MAXNAME);
            active_players[i].name[MAXNAME] = '\0';
            active_players[i].in_use = 1;
            return 0;
        }
    }
    return -1;
}

static void remove_active_name(const char *name) {
    for (int i=0;i<MAX_ACTIVE_PLAYERS;i++) {
        if (active_players[i].in_use && strcmp(active_players[i].name, name) == 0) {
            active_players[i].in_use = 0;
            active_players[i].name[0] = '\0';
            return;
        }
    }
}

static void board_to_str(int piles[NP], char *out, size_t outsz) {
    snprintf(out, outsz, "%d %d %d %d %d", piles[0],piles[1],piles[2],piles[3],piles[4]);
}
static int board_empty(int piles[NP]) {
    for (int i=0;i<NP;i++) if (piles[i] != 0) return 0;
    return 1;
}

static int fail_closes(const char *field) {
    if (!field) return 1;
    int code = atoi(field);
    if (code == 10 || code == 21 || code == 22 || code == 23 || code == 24) return 1;
    return 0;
}

static void handle_game(int c1, int c2, const char *n1, const char *n2) {
 
    char f1[128], f2[128];
    snprintf(f1, sizeof(f1), "1|%s", n2); 
    snprintf(f2, sizeof(f2), "2|%s", n1);
    if (send_msg(c1, "NAME", f1) < 0 || send_msg(c2, "NAME", f2) < 0) {
        close(c1); close(c2);
        remove_active_name(n1); remove_active_name(n2);
        exit(1);
    }

    int piles[NP]; for (int i=0;i<NP;i++) piles[i] = START_PILES[i];
    int turn = 1;
    for (;;) {
        char board[64]; board_to_str(piles, board, sizeof(board));
        char playf[128]; snprintf(playf, sizeof(playf), "%d|%s", turn, board);
        if (send_msg(c1, "PLAY", playf) < 0 || send_msg(c2, "PLAY", playf) < 0) {
            break;
        }

        int maxfd = c1 > c2 ? c1 : c2;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(c1, &rfds);
        FD_SET(c2, &rfds);
        int rv = select(maxfd+1, &rfds, NULL, NULL, NULL);
        if (rv < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int processed_move = 0;
        for (int check = 0; check < 2; check++) {
            int fd = (check == 0) ? c1 : c2;
            int pnum = (fd == c1) ? 1 : 2;
            if (!FD_ISSET(fd, &rfds)) continue;
            struct ngp_msg *m = recv_ngp(fd);
            if (!m) {
                int winner = (pnum == 1) ? 2 : 1;
                char final[128]; board_to_str(piles, final, sizeof(final));
                char overf[256]; snprintf(overf, sizeof(overf), "%d|%s|Forfeit", winner, final);
                int otherfd = (fd==c1) ? c2 : c1;
                send_msg(otherfd, "OVER", overf);
                close(c1); close(c2);
                remove_active_name(n1); remove_active_name(n2);
                exit(0);
            }
            if (strcmp(m->type, "MOVE") != 0) {
                if (strcmp(m->type, "OPEN") == 0) {
                    send_msg(fd, "FAIL", "23 Already Open");
                    free_ngp(m);
                    close(c1); close(c2);
                    remove_active_name(n1); remove_active_name(n2);
                    exit(0);
                } else {
                    
                    send_msg(fd, "FAIL", "10 Invalid");
                    free_ngp(m);
                    close(c1); close(c2);
                    remove_active_name(n1); remove_active_name(n2);
                    exit(0);
                }
            }
            if (m->nfields != 2) {
                send_msg(fd, "FAIL", "10 Invalid");
                free_ngp(m);
                close(c1); close(c2);
                remove_active_name(n1); remove_active_name(n2);
                exit(0);
            }
            if (pnum != turn) {
                send_msg(fd, "FAIL", "31 Impatient");
                free_ngp(m);
                continue;
            }
            int pile = atoi(m->fields[0]);
            int qty = atoi(m->fields[1]);
            free_ngp(m);
            if (pile < 1 || pile > NP) {
                send_msg(fd, "FAIL", "32 Pile Index");
                continue;
            }
            if (qty < 1 || qty > piles[pile-1]) {
                send_msg(fd, "FAIL", "33 Quantity");
                continue;
            }
            piles[pile-1] -= qty;
            processed_move = 1;
            if (board_empty(piles)) {
                char final[128]; board_to_str(piles, final, sizeof(final));
                char overf[128]; snprintf(overf, sizeof(overf), "%d|%s|", pnum, final);
                send_msg(c1, "OVER", overf);
                send_msg(c2, "OVER", overf);
                close(c1); close(c2);
                remove_active_name(n1); remove_active_name(n2);
                exit(0);
            }
            turn = (turn == 1) ? 2 : 1;
            break;
        } 
        (void)processed_move;
    } 

    close(c1); close(c2);
    remove_active_name(n1); remove_active_name(n2);
    exit(0);
}

static void sigchld_handler(int sig) {
    (void)sig;
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

struct waiting {
    int fd;
    char *name; 
    struct waiting *next;
};

static void free_wait_node(struct waiting *w) {
    if (!w) return;
    if (w->fd >= 0) close(w->fd);
    if (w->name) free(w->name);
    free(w);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }
    init_active_players();
    signal(SIGCHLD, sigchld_handler);

    int listenfd = open_listener(argv[1], 10);
    if (listenfd < 0) {
        fprintf(stderr, "Failed to open listener on %s\n", argv[1]);
        return 1;
    }
    printf("nimd listening on %s\n", argv[1]);
    struct waiting *wait_head = NULL, *wait_tail = NULL;

    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listenfd, &rfds);
        int maxfd = listenfd;
        for (struct waiting *w = wait_head; w; w = w->next) {
            FD_SET(w->fd, &rfds);
            if (w->fd > maxfd) maxfd = w->fd;
        }
        int rv = select(maxfd+1, &rfds, NULL, NULL, NULL);
        if (rv < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (FD_ISSET(listenfd, &rfds)) {
            int c = accept(listenfd, NULL, NULL);
            if (c < 0) {
                if (errno == EINTR) continue;
                perror("accept");
                break;
            }
            struct ngp_msg *m = recv_ngp(c);
            if (!m) { close(c); continue; }
            if (strcmp(m->type, "OPEN") != 0 || m->nfields < 1) {
                send_msg(c, "FAIL", "10 Invalid");
                free_ngp(m); close(c);
                continue;
            }
            char *name = m->fields[0];
            if (!valid_name(name)) {
                send_msg(c, "FAIL", "21 Long Name");
                free_ngp(m); close(c);
                continue;
            }
            if (is_active_name(name)) {
                send_msg(c, "FAIL", "22 Already Playing");
                free_ngp(m); close(c);
                continue;
            }
            if (send_msg(c, "WAIT", "") < 0) {
                free_ngp(m); close(c); continue;
            }
            struct waiting *node = malloc(sizeof(*node));
            node->fd = c;
            node->name = strdup(name);
            node->next = NULL;
            if (!wait_head) wait_head = wait_tail = node;
            else { wait_tail->next = node; wait_tail = node; }
            printf("[PARENT] waiting: %s fd=%d\n", node->name, node->fd);
            free_ngp(m);
        }
        struct waiting *prev = NULL, *cur = wait_head;
        while (cur) {
            struct waiting *next = cur->next;
            if (FD_ISSET(cur->fd, &rfds)) {
                struct ngp_msg *m = recv_ngp(cur->fd);
                if (!m) {
                    printf("[PARENT] waiting client %s disconnected\n", cur->name);
                    if (prev) prev->next = next; else wait_head = next;
                    if (!next) wait_tail = prev;
                    free_wait_node(cur);
                    cur = next;
                    continue;
                }
                if (strcmp(m->type, "OPEN") == 0) {
                    send_msg(cur->fd, "FAIL", "23 Already Open");
                    free_ngp(m);
                    if (prev) prev->next = next; else wait_head = next;
                    if (!next) wait_tail = prev;
                    free_wait_node(cur);
                    cur = next;
                    continue;
                } else if (strcmp(m->type, "MOVE") == 0) {
                    send_msg(cur->fd, "FAIL", "24 Not Playing");
                    free_ngp(m);
                    if (prev) prev->next = next; else wait_head = next;
                    if (!next) wait_tail = prev;
                    free_wait_node(cur);
                    cur = next;
                    continue;
                } else {
                    send_msg(cur->fd, "FAIL", "10 Invalid");
                    free_ngp(m);
                    if (prev) prev->next = next; else wait_head = next;
                    if (!next) wait_tail = prev;
                    free_wait_node(cur);
                    cur = next;
                    continue;
                }
            } else {
                prev = cur;
                cur = next;
            }
        }
        while (wait_head && wait_head->next) {
            struct waiting *a = wait_head;
            struct waiting *b = wait_head->next;
            wait_head = b->next;
            if (!wait_head) wait_tail = NULL;
            int c1 = a->fd, c2 = b->fd;
            char *n1 = a->name, *n2 = b->name;
            printf("[PARENT] pairing %s (fd=%d) vs %s (fd=%d)\n", n1, c1, n2, c2);
            add_active_name(n1);
            add_active_name(n2);
            pid_t pid = fork();
            if (pid < 0) {
                perror("fork");
                send_msg(c1, "FAIL", "10 Invalid");
                send_msg(c2, "FAIL", "10 Invalid");
                close(c1); close(c2);
                remove_active_name(n1);
                remove_active_name(n2);
                free(n1); free(n2); free(a); free(b);
                continue;
            }
            if (pid == 0) {
                close(listenfd);
                handle_game(c1, c2, n1, n2);
                exit(0);
            } else {
                close(c1); close(c2);
                free(n1); free(n2);
                free(a); free(b);
            }
        } 
    } 
    close(listenfd);
    return 0;
}
