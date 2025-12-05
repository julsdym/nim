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
#include "network.h"
#include "pbuf.h"


#define MAXNAME 72
#define BUFLEN 512
#define MAX_ACTIVE_PLAYERS 100


// Active player tracking - using shared memory for fork()
typedef struct {
    char name[MAXNAME + 1];
    int in_use;
} ActivePlayer;


static ActivePlayer *active_players = NULL;
static int *num_active = NULL;


// Player connection state
typedef enum {
    STATE_CONNECTED,
    STATE_OPENED,
    STATE_MATCHED,
    STATE_PLAYING
} PlayerState;


static void init_shared_memory() {
    active_players = mmap(NULL, sizeof(ActivePlayer) * MAX_ACTIVE_PLAYERS,
                          PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    num_active = mmap(NULL, sizeof(int),
                      PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *num_active = 0;
    for (int i = 0; i < MAX_ACTIVE_PLAYERS; i++) {
        active_players[i].in_use = 0;
    }
}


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
    if (fields && strlen(fields) > 0) {
        snprintf(middle, sizeof(middle), "%s|%s", type, fields);
    } else {
        snprintf(middle, sizeof(middle), "%s|", type);
    }
   
    size_t middle_len = strlen(middle);
   
    // Ensure it ends with |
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
   
    // Check type field ends with |
    if (buf[4] != '|') { free(buf); return NULL; }
   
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
            if (!f) {
                free(buf);
                for (int i=0;i<nfields;i++) free(fields[i]);
                free(fields);
                return NULL;
            }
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


static int is_player_active(const char *name) {
    for (int i = 0; i < *num_active; i++) {
        if (active_players[i].in_use && strcmp(active_players[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}


static int add_active_player(const char *name) {
    for (int i = 0; i < MAX_ACTIVE_PLAYERS; i++) {
        if (!active_players[i].in_use) {
            strncpy(active_players[i].name, name, MAXNAME);
            active_players[i].name[MAXNAME] = '\0';
            active_players[i].in_use = 1;
            if (i >= *num_active) *num_active = i + 1;
            return i;
        }
    }
    return -1;
}


static void remove_active_player(const char *name) {
    for (int i = 0; i < *num_active; i++) {
        if (active_players[i].in_use && strcmp(active_players[i].name, name) == 0) {
            active_players[i].in_use = 0;
            return;
        }
    }
}


static void board_to_str(int piles[5], char *out, size_t outsz) {
    snprintf(out, outsz, "%d %d %d %d %d", piles[0],piles[1],piles[2],piles[3],piles[4]);
}


static int board_empty(int piles[5]) {
    for (int i=0;i<5;i++) if (piles[i] != 0) return 0;
    return 1;
}


static void handle_game(int c1, int c2, char *name1, char *name2) {
    char fields1[128], fields2[128];
    snprintf(fields1, sizeof(fields1), "1|%s|", name2);
    snprintf(fields2, sizeof(fields2), "2|%s|", name1);
    send_msg(c1, "NAME", fields1);
    send_msg(c2, "NAME", fields2);
   
    int piles[5] = {1,3,5,7,9};
    int turn = 1;
    int game_over = 0;
   
    printf("Game started: %s (Player 1) vs %s (Player 2)\n", name1, name2);
   
    while (!game_over) {
        char boardstr[64];
        board_to_str(piles, boardstr, sizeof(boardstr));
        char playfields[128];
        snprintf(playfields, sizeof(playfields), "%d|%s|", turn, boardstr);
       
        printf("Sending PLAY to both players: turn=%d, board=%s\n", turn, boardstr);
        send_msg(c1, "PLAY", playfields);
        send_msg(c2, "PLAY", playfields);
       
        int curfd = (turn == 1) ? c1 : c2;
        int otherfd = (turn == 1) ? c2 : c1;
       
        struct ngp_msg *mm = recv_ngp(curfd);
        if (!mm) {
            // Player disconnected - forfeit
            printf("Player %d disconnected - forfeit\n", turn);
            char final[128], overfields[128];
            board_to_str(piles, final, sizeof(final));
            snprintf(overfields, sizeof(overfields), "%d|%s|Forfeit|", (turn==1)?2:1, final);
            send_msg(otherfd, "OVER", overfields);
            game_over = 1;
            break;
        }
       
        if (strcmp(mm->type, "MOVE") != 0 || mm->nfields < 2) {
            printf("Invalid message type from player %d\n", turn);
            send_msg(curfd, "FAIL", "10 Invalid|");
            free_ngp(mm);
            game_over = 1;
            break;
        }
       
        int pile = atoi(mm->fields[0]);
        int qty = atoi(mm->fields[1]);
        free_ngp(mm);
       
        printf("Player %d (%s) requests: pile=%d, qty=%d (pile has %d)\n",
               turn, (turn==1)?name1:name2, pile, qty, (pile>=1 && pile<=5)?piles[pile-1]:-1);
       
        if (pile < 1 || pile > 5) {
            printf("Error: Pile index out of range\n");
            send_msg(curfd, "FAIL", "32 Pile Index|");
            game_over = 1;
            break;
        }
        if (qty < 1 || qty > piles[pile-1]) {
            printf("Error: Invalid quantity (requested %d, available %d)\n", qty, piles[pile-1]);
            send_msg(curfd, "FAIL", "33 Quantity|");
            game_over = 1;
            break;
        }
       
        piles[pile-1] -= qty;
        printf("Player %d (%s) removed %d from pile %d. New pile value: %d\n",
               turn, (turn==1)?name1:name2, qty, pile, piles[pile-1]);
       
        if (board_empty(piles)) {
            printf("Game over! Player %d (%s) wins!\n", turn, (turn==1)?name1:name2);
            char final[128], overfields[128];
            board_to_str(piles, final, sizeof(final));
            snprintf(overfields, sizeof(overfields), "%d|%s||", turn, final);
            send_msg(c1, "OVER", overfields);
            send_msg(c2, "OVER", overfields);
            game_over = 1;
            break;
        }
        turn = (turn == 1) ? 2 : 1;
    }
   
    close(c1);
    close(c2);
    remove_active_player(name1);
    remove_active_player(name2);
    printf("Game ended, players removed from active list\n");
}


static void sigchld_handler(int sig) {
    (void)sig;
    while (waitpid(-1, NULL, WNOHANG) > 0);
}


int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return EXIT_FAILURE;
    }
   
    // Initialize shared memory for active players
    init_shared_memory();
   
    // Setup signal handler for child processes
    signal(SIGCHLD, sigchld_handler);
   
    int listen_sock = open_listener(argv[1], 10);
    if (listen_sock < 0) {
        fprintf(stderr, "Failed to open listener on %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    printf("nimd listening on %s\n", argv[1]);
   
    for (;;) {
        printf("Waiting for player 1...\n");
        int c1 = accept(listen_sock, NULL, NULL);
        if (c1 < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        printf("Player 1 connected (fd=%d)\n", c1);
       
        struct ngp_msg *m = recv_ngp(c1);
        if (!m || strcmp(m->type, "OPEN") != 0 || m->nfields < 1) {
            send_msg(c1, "FAIL", "10 Invalid|");
            close(c1);
            if (m) free_ngp(m);
            continue;
        }
       
        char *name1 = strdup(m->fields[0]);
        free_ngp(m);
       
        if (!name1 || strlen(name1) > MAXNAME) {
            send_msg(c1, "FAIL", "21 Long Name|");
            close(c1);
            if (name1) free(name1);
            continue;
        }
       
        // Check if already playing
        if (is_player_active(name1)) {
            send_msg(c1, "FAIL", "22 Already Playing|");
            close(c1);
            free(name1);
            continue;
        }
       
        send_msg(c1, "WAIT", "");
        printf("Player 1 is '%s'\n", name1);
       
        printf("Waiting for player 2...\n");
        int c2 = accept(listen_sock, NULL, NULL);
        if (c2 < 0) {
            if (errno == EINTR) {
                close(c1);
                free(name1);
                continue;
            }
            perror("accept");
            close(c1);
            free(name1);
            break;
        }
        printf("Player 2 connected (fd=%d)\n", c2);
       
        m = recv_ngp(c2);
        if (!m || strcmp(m->type, "OPEN") != 0 || m->nfields < 1) {
            send_msg(c2, "FAIL", "10 Invalid|");
            close(c2);
            if (m) free_ngp(m);
            close(c1);
            free(name1);
            continue;
        }
       
        char *name2 = strdup(m->fields[0]);
        free_ngp(m);
       
        if (!name2 || strlen(name2) > MAXNAME) {
            send_msg(c2, "FAIL", "21 Long Name|");
            close(c2);
            if (name2) free(name2);
            close(c1);
            free(name1);
            continue;
        }
       
        // Check if already playing
        if (is_player_active(name2)) {
            send_msg(c2, "FAIL", "22 Already Playing|");
            close(c2);
            free(name2);
            close(c1);
            free(name1);
            continue;
        }
       
        send_msg(c2, "WAIT", "");
        printf("Player 2 is '%s'\n", name2);
       
        // Add both players to active list
        add_active_player(name1);
        add_active_player(name2);
       
        // Fork to handle game concurrently
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            close(c1);
            close(c2);
            remove_active_player(name1);
            remove_active_player(name2);
            free(name1);
            free(name2);
            continue;
        }
       
        if (pid == 0) {
            // Child process - handle the game
            close(listen_sock);
            handle_game(c1, c2, name1, name2);
            free(name1);
            free(name2);
            exit(EXIT_SUCCESS);
        } else {
            // Parent process - close game sockets and continue accepting
            close(c1);
            close(c2);
            free(name1);
            free(name2);
        }
    }
   
    close(listen_sock);
    return EXIT_SUCCESS;
}



