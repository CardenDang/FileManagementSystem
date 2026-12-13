/*
 * CS-149 Week 14: File System Implementation in C
 *
 * Commands (names are at most 8 characters, commands are not case-sensitive):
 *   CREATE U name       Create an empty regular file in the current directory
 *   CREATE D name       Create a subdirectory in the current directory
 *   DELETE name         Delete a file or an empty subdirectory
 *   OPEN I|O|U name     Open a file for input, output (append) or update
 *   CLOSE               Close the open file
 *   READ n              Read up to n bytes from the open file
 *   WRITE n data        Write n bytes at the current position (spaces kept)
 *   SEEK n              Move the file position to byte n
 *   DIR                 List the current directory
 *   CD name             Change into a subdirectory (CD .. goes back up)
 *   ROOT                Return to the root directory
 *   HELP                Show this command list
 *   EXIT                Quit
 *
 * Compile: gcc -std=c11 -Wall -Wextra -Wpedantic -o filesystem filesystem.c
 * Run:     ./filesystem
 */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NUM_SECTORS 100
#define SECTOR_SIZE 512
#define DIR_ENTRIES 25
#define DATA_BYTES 504
#define MAX_NAME_LEN 8
#define MAX_FILE_SIZE SHRT_MAX      
#define CMD_BUF 65536  

union block {
    struct {
        int back;
        int frwd;
        int free;
        struct {
            char type;      
            char name[9];
            int link;       
            short size;     
        } dir[25];
    } directory;
    struct {
        int backf;
        int frwdf;
        char userdata[504];
    } data;
};

union block sector[100];

/* Shorthand for entry i of directory sector s. */
#define ENTRY(s, i) (sector[(s)].directory.dir[(i)])

/* ------------------------------------------------------------------ */
/* Free-sector linked list                                             */
/* ------------------------------------------------------------------ */

struct nodeType {
    int info;
    struct nodeType *link;
};

static struct nodeType *freeList = NULL;

/* Create the initial list holding sector numbers 1 through 99. */
static void buildList(void)
{
    struct nodeType *tail = NULL;

    freeList = NULL;
    for (int i = 1; i < NUM_SECTORS; i++) {
        struct nodeType *n = malloc(sizeof *n);
        if (n == NULL) {
            fprintf(stderr, "Fatal: out of memory.\n");
            exit(1);
        }
        n->info = i;
        n->link = NULL;
        if (tail == NULL)
            freeList = n;
        else
            tail->link = n;
        tail = n;
    }
}

/* Remove one free sector from the list and return its number (-1 if none). */
static int Remove(void)
{
    struct nodeType *n = freeList;
    int s;

    if (n == NULL)
        return -1;
    s = n->info;
    freeList = n->link;
    free(n);
    return s;
}

/*
 * Return a sector to the free list. The list is kept in ascending order and
 * a sector already in the list (or sector 0) is rejected, so a sector can
 * never appear twice. Returns 1 on success, 0 otherwise.
 */
static int Insert(int s)
{
    struct nodeType **pp = &freeList;
    struct nodeType *n;

    if (s < 1 || s >= NUM_SECTORS)
        return 0;
    while (*pp != NULL && (*pp)->info < s)
        pp = &(*pp)->link;
    if (*pp != NULL && (*pp)->info == s)
        return 0;

    n = malloc(sizeof *n);
    if (n == NULL) {
        fprintf(stderr, "Fatal: out of memory.\n");
        exit(1);
    }
    n->info = s;
    n->link = *pp;
    *pp = n;
    return 1;
}

static int countFree(void)
{
    int count = 0;

    for (struct nodeType *n = freeList; n != NULL; n = n->link)
        count++;
    return count;
}

static void destroyList(void)
{
    while (freeList != NULL)
        Remove();
}

/* ------------------------------------------------------------------ */
/* Sector initialization                                               */
/* ------------------------------------------------------------------ */

/* Initialize any sector as an empty directory sector. */
static void initDir(int s)
{
    memset(&sector[s], 0, sizeof sector[s]);
    sector[s].directory.back = -1;
    sector[s].directory.frwd = -1;
    sector[s].directory.free = DIR_ENTRIES;
    for (int i = 0; i < DIR_ENTRIES; i++)
        ENTRY(s, i).type = 'F';
}

/* Initialize a sector as an empty file-data sector. */
static void initData(int s, int back)
{
    memset(&sector[s], 0, sizeof sector[s]);
    sector[s].data.backf = back;
    sector[s].data.frwdf = 0;
}

/* ------------------------------------------------------------------ */
/* Current directory and open-file state                               */
/* ------------------------------------------------------------------ */

static int cwd = 0;                          
static int depth = 0;                        
static int pathSec[NUM_SECTORS];             
static char pathName[NUM_SECTORS][MAX_NAME_LEN + 1];

typedef struct {
    int is_open;
    int dir_sector;     
    int entry;          
    char mode;          
    int pos;            
} OpenFile;

static OpenFile openFile;

/* ------------------------------------------------------------------ */
/* Directory helpers                                                   */
/* ------------------------------------------------------------------ */

/* Next sector in a directory chain, or 0 at the end (0 or -1 both end it). */
static int next_dir(int s)
{
    int n = sector[s].directory.frwd;
    return n > 0 ? n : 0;
}

static int last_dir_sector(int dir)
{
    int s = dir;

    while (next_dir(s) != 0)
        s = next_dir(s);
    return s;
}

/* Find an occupied entry by name anywhere in the directory chain. */
static int find_entry(int dir, const char *name, int *sec, int *idx)
{
    for (int s = dir; ; ) {
        for (int i = 0; i < DIR_ENTRIES; i++) {
            if (ENTRY(s, i).type != 'F' && strcmp(ENTRY(s, i).name, name) == 0) {
                *sec = s;
                *idx = i;
                return 1;
            }
        }
        s = next_dir(s);
        if (s == 0)
            break;
    }
    return 0;
}

/* Find an unused entry anywhere in the directory chain. */
static int find_free_entry(int dir, int *sec, int *idx)
{
    for (int s = dir; ; ) {
        if (sector[s].directory.free > 0) {
            for (int i = 0; i < DIR_ENTRIES; i++) {
                if (ENTRY(s, i).type == 'F') {
                    *sec = s;
                    *idx = i;
                    return 1;
                }
            }
        }
        s = next_dir(s);
        if (s == 0)
            break;
    }
    return 0;
}

static int dir_is_empty(int dir)
{
    for (int s = dir; ; ) {
        if (sector[s].directory.free != DIR_ENTRIES)
            return 0;
        s = next_dir(s);
        if (s == 0)
            break;
    }
    return 1;
}

static void print_path(void)
{
    if (depth == 0) {
        putchar('/');
        return;
    }
    for (int i = 0; i < depth; i++)
        printf("/%s", pathName[i]);
}

/* ------------------------------------------------------------------ */
/* File data helpers                                                   */
/* ------------------------------------------------------------------ */

/* Return the next data sector of a file, allocating one if needed. */
static int advance_alloc(int s)
{
    int nx = sector[s].data.frwdf;

    if (nx == 0) {
        nx = Remove();
        initData(nx, s);
        sector[s].data.frwdf = nx;
    }
    return nx;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void cmd_create(char type, const char *name)
{
    int sec = 0, idx = 0, link = 0;
    int have_slot;
    int needed;

    if (find_entry(cwd, name, &sec, &idx)) {
        printf("Error: '%s' already exists in this directory.\n", name);
        return;
    }

    have_slot = find_free_entry(cwd, &sec, &idx);
    needed = (have_slot ? 0 : 1) + (type == 'D' ? 1 : 0);
    if (countFree() < needed) {
        printf("Error: not enough free sectors (%d needed, %d free).\n",
               needed, countFree());
        return;
    }

    if (!have_slot) {
        /* Extend the current directory with another directory sector. */
        int last = last_dir_sector(cwd);
        int ns = Remove();

        initDir(ns);
        sector[ns].directory.back = last;
        sector[last].directory.frwd = ns;
        sec = ns;
        idx = 0;
    }

    if (type == 'D') {
        link = Remove();
        initDir(link);
    }

    ENTRY(sec, idx).type = type;
    memcpy(ENTRY(sec, idx).name, name, strlen(name) + 1);
    ENTRY(sec, idx).link = link;
    ENTRY(sec, idx).size = 0;
    sector[sec].directory.free--;

    if (type == 'D')
        printf("Created directory '%s' (sector %d).\n", name, link);
    else
        printf("Created file '%s'.\n", name);
}

static void cmd_delete(const char *name)
{
    int sec, idx;
    int s, next;

    if (!find_entry(cwd, name, &sec, &idx)) {
        printf("Error: '%s' was not found.\n", name);
        return;
    }

    if (ENTRY(sec, idx).type == 'U') {
        if (openFile.is_open && openFile.dir_sector == sec && openFile.entry == idx) {
            printf("Error: '%s' is currently open. CLOSE it first.\n", name);
            return;
        }
        /* Return every data sector in the file's chain to the free list. */
        s = ENTRY(sec, idx).link;
        while (s != 0) {
            next = sector[s].data.frwdf;
            memset(&sector[s], 0, sizeof sector[s]);
            Insert(s);
            s = next;
        }
    } else {
        if (!dir_is_empty(ENTRY(sec, idx).link)) {
            printf("Error: directory '%s' is not empty.\n", name);
            return;
        }
        /* Return every sector of the (empty) directory chain. */
        s = ENTRY(sec, idx).link;
        while (s > 0) {
            next = next_dir(s);
            memset(&sector[s], 0, sizeof sector[s]);
            Insert(s);
            s = next;
        }
    }

    printf("Deleted '%s'.\n", name);
    memset(&ENTRY(sec, idx), 0, sizeof ENTRY(sec, idx));
    ENTRY(sec, idx).type = 'F';
    sector[sec].directory.free++;
}

static void cmd_open(char mode, const char *name)
{
    int sec, idx;

    if (openFile.is_open) {
        printf("Error: a file is already open. CLOSE it first.\n");
        return;
    }
    if (!find_entry(cwd, name, &sec, &idx)) {
        printf("Error: '%s' was not found.\n", name);
        return;
    }
    if (ENTRY(sec, idx).type == 'D') {
        printf("Error: '%s' is a directory, not a regular file.\n", name);
        return;
    }

    openFile.is_open = 1;
    openFile.dir_sector = sec;
    openFile.entry = idx;
    openFile.mode = mode;
    openFile.pos = (mode == 'O') ? ENTRY(sec, idx).size : 0;
    printf("Opened '%s' (mode %c), position %d.\n", name, mode, openFile.pos);
}

static void cmd_close(void)
{
    if (!openFile.is_open) {
        printf("Error: no file is open.\n");
        return;
    }
    openFile.is_open = 0;
    printf("File closed.\n");
}

static void cmd_read(int n)
{
    int sec, idx, size, pos, count, s, off, done = 0;

    if (!openFile.is_open) {
        printf("Error: no file is open.\n");
        return;
    }
    if (openFile.mode == 'O') {
        printf("Error: file is open for output only; it cannot be read.\n");
        return;
    }

    sec = openFile.dir_sector;
    idx = openFile.entry;
    size = ENTRY(sec, idx).size;
    pos = openFile.pos;

    if (pos >= size) {
        printf("End of file: 0 bytes read.\n");
        return;
    }

    count = (n < size - pos) ? n : size - pos;

    /* Walk the sector chain to the sector that holds the current position. */
    s = ENTRY(sec, idx).link;
    for (int i = 0; i < pos / DATA_BYTES && s != 0; i++)
        s = sector[s].data.frwdf;
    off = pos % DATA_BYTES;

    while (done < count && s != 0) {
        int chunk = DATA_BYTES - off;

        if (chunk > count - done)
            chunk = count - done;
        fwrite(&sector[s].data.userdata[off], 1, (size_t)chunk, stdout);
        done += chunk;
        off = 0;
        s = sector[s].data.frwdf;
    }

    openFile.pos += done;
    printf("\n[read %d byte%s, position is now %d]\n",
           done, done == 1 ? "" : "s", openFile.pos);
}

static void cmd_write(int n, const char *data)
{
    int sec, idx, size, pos, new_size, have, need, s, off, done = 0;
    long new_end;

    if (!openFile.is_open) {
        printf("Error: no file is open.\n");
        return;
    }
    if (openFile.mode == 'I') {
        printf("Error: file is open for input only; it cannot be written.\n");
        return;
    }

    sec = openFile.dir_sector;
    idx = openFile.entry;
    size = ENTRY(sec, idx).size;
    pos = openFile.pos;

    new_end = (long)pos + n;
    if (new_end > MAX_FILE_SIZE) {
        printf("Error: file size cannot exceed %d bytes.\n", MAX_FILE_SIZE);
        return;
    }
    new_size = (new_end > size) ? (int)new_end : size;

    /* Check there are enough free sectors before changing anything. */
    have = (size + DATA_BYTES - 1) / DATA_BYTES;
    need = (new_size + DATA_BYTES - 1) / DATA_BYTES - have;
    if (countFree() < need) {
        printf("Error: disk full (%d more sector%s needed, %d free). Nothing written.\n",
               need, need == 1 ? "" : "s", countFree());
        return;
    }

    /* A new file has no data sector until the first write. */
    s = ENTRY(sec, idx).link;
    if (s == 0) {
        s = Remove();
        initData(s, 0);
        ENTRY(sec, idx).link = s;
    }

    /* Move to the sector that holds the current position. */
    for (int i = 0; i < pos / DATA_BYTES; i++)
        s = advance_alloc(s);
    off = pos % DATA_BYTES;

    while (done < n) {
        int chunk = DATA_BYTES - off;

        if (chunk > n - done)
            chunk = n - done;
        memcpy(&sector[s].data.userdata[off], data + done, (size_t)chunk);
        done += chunk;
        off = 0;
        if (done < n)
            s = advance_alloc(s);
    }

    openFile.pos += n;
    ENTRY(sec, idx).size = (short)new_size;
    printf("Wrote %d byte%s; position is now %d, file size is %d.\n",
           n, n == 1 ? "" : "s", openFile.pos, new_size);
}

static void cmd_seek(int n)
{
    int size;

    if (!openFile.is_open) {
        printf("Error: no file is open.\n");
        return;
    }
    size = ENTRY(openFile.dir_sector, openFile.entry).size;
    if (n < 0 || n > size) {
        printf("Error: position must be between 0 and %d.\n", size);
        return;
    }
    openFile.pos = n;
    printf("Position is now %d.\n", n);
}

static void cmd_dir(void)
{
    int count = 0;

    printf("Directory of ");
    print_path();
    putchar('\n');

    for (int s = cwd; ; ) {
        for (int i = 0; i < DIR_ENTRIES; i++) {
            if (ENTRY(s, i).type == 'F')
                continue;
            if (ENTRY(s, i).type == 'D')
                printf("  D  %-8s\n", ENTRY(s, i).name);
            else
                printf("  U  %-8s %6d bytes\n", ENTRY(s, i).name, ENTRY(s, i).size);
            count++;
        }
        s = next_dir(s);
        if (s == 0)
            break;
    }
    if (count == 0)
        printf("  (empty)\n");
}

static void cmd_cd(const char *name)
{
    int sec, idx;

    if (strcmp(name, "..") == 0) {
        if (depth == 0) {
            printf("Error: already in the root directory.\n");
            return;
        }
        depth--;
        cwd = depth > 0 ? pathSec[depth - 1] : 0;
        return;
    }

    if (!find_entry(cwd, name, &sec, &idx)) {
        printf("Error: '%s' was not found.\n", name);
        return;
    }
    if (ENTRY(sec, idx).type != 'D') {
        printf("Error: '%s' is not a directory.\n", name);
        return;
    }

    cwd = ENTRY(sec, idx).link;
    pathSec[depth] = cwd;
    memcpy(pathName[depth], name, strlen(name) + 1);
    depth++;
}

static void cmd_root(void)
{
    cwd = 0;
    depth = 0;
}

static void print_help(void)
{
    printf("Commands (names are at most %d characters):\n", MAX_NAME_LEN);
    printf("  CREATE U name      create an empty file\n");
    printf("  CREATE D name      create a subdirectory\n");
    printf("  DELETE name        delete a file or an empty subdirectory\n");
    printf("  OPEN I|O|U name    open for input, output (append) or update\n");
    printf("  CLOSE              close the open file\n");
    printf("  READ n             read up to n bytes\n");
    printf("  WRITE n data       write n bytes (WRITE 5 HELLO or WRITE 6 WORLD)\n");
    printf("  SEEK n             set the file position to byte n\n");
    printf("  DIR                list the current directory\n");
    printf("  CD name            enter a subdirectory (CD .. goes up)\n");
    printf("  ROOT               go to the root directory\n");
    printf("  EXIT               quit\n");
}

/* ------------------------------------------------------------------ */
/* Command-line parsing                                                */
/* ------------------------------------------------------------------ */

/*
 * Copy the next whitespace-delimited token into out (capacity cap).
 * Returns 1 for a token, 0 if none are left, -1 if the token was too long.
 */
static int next_token(char **p, char *out, size_t cap)
{
    char *s = *p;
    size_t n = 0;

    while (isspace((unsigned char)*s))
        s++;
    if (*s == '\0') {
        *p = s;
        return 0;
    }
    while (*s != '\0' && !isspace((unsigned char)*s)) {
        if (n < cap - 1)
            out[n] = *s;
        n++;
        s++;
    }
    *p = s;
    if (n >= cap) {
        out[cap - 1] = '\0';
        return -1;
    }
    out[n] = '\0';
    return 1;
}

static void upcase(char *s)
{
    for (; *s != '\0'; s++)
        *s = (char)toupper((unsigned char)*s);
}

static int expect_end(char *p)
{
    char extra[32];

    if (next_token(&p, extra, sizeof extra) != 0) {
        printf("Error: too many arguments. Type HELP for the command list.\n");
        return 0;
    }
    return 1;
}

static int read_name(char **p, char *name)
{
    int t = next_token(p, name, 32);

    if (t == 0) {
        printf("Error: a name is required. Type HELP for the command list.\n");
        return 0;
    }
    if (t < 0 || strlen(name) > MAX_NAME_LEN) {
        printf("Error: names are limited to %d characters.\n", MAX_NAME_LEN);
        return 0;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        printf("Error: '%s' is not a valid file or directory name.\n", name);
        return 0;
    }
    return 1;
}

/* Parse a non-negative whole number from the next token. */
static int read_number(char **p, int *value, int min_value)
{
    char tok[32];
    char *end;
    long v;
    int t = next_token(p, tok, sizeof tok);

    if (t <= 0) {
        printf("Error: a number is required. Type HELP for the command list.\n");
        return 0;
    }
    errno = 0;
    v = strtol(tok, &end, 10);
    if (*end != '\0' || errno == ERANGE || v < min_value || v > INT_MAX) {
        printf("Error: '%s' is not a valid number (minimum %d).\n", tok, min_value);
        return 0;
    }
    *value = (int)v;
    return 1;
}

/* Run one command line. Returns 0 when the program should exit. */
static int process(char *line)
{
    char *p = line;
    char cmd[32];
    int t = next_token(&p, cmd, sizeof cmd);

    if (t == 0)
        return 1;
    if (t < 0) {
        printf("Error: unknown command. Type HELP for the command list.\n");
        return 1;
    }
    upcase(cmd);

    if (strcmp(cmd, "CREATE") == 0) {
        char ty[32], name[32];

        if (next_token(&p, ty, sizeof ty) != 1) {
            printf("Usage: CREATE U name  |  CREATE D name\n");
            return 1;
        }
        upcase(ty);
        if (strcmp(ty, "U") != 0 && strcmp(ty, "D") != 0) {
            printf("Usage: CREATE U name  |  CREATE D name\n");
            return 1;
        }
        if (read_name(&p, name) && expect_end(p))
            cmd_create(ty[0], name);
    } else if (strcmp(cmd, "DELETE") == 0) {
        char name[32];

        if (read_name(&p, name) && expect_end(p))
            cmd_delete(name);
    } else if (strcmp(cmd, "OPEN") == 0) {
        char mode[32], name[32];

        if (next_token(&p, mode, sizeof mode) != 1) {
            printf("Usage: OPEN I|O|U name\n");
            return 1;
        }
        upcase(mode);
        if (strcmp(mode, "I") != 0 && strcmp(mode, "O") != 0 && strcmp(mode, "U") != 0) {
            printf("Usage: OPEN I|O|U name\n");
            return 1;
        }
        if (read_name(&p, name) && expect_end(p))
            cmd_open(mode[0], name);
    } else if (strcmp(cmd, "CLOSE") == 0) {
        if (expect_end(p))
            cmd_close();
    } else if (strcmp(cmd, "READ") == 0) {
        int n;

        if (read_number(&p, &n, 1) && expect_end(p))
            cmd_read(n);
    } else if (strcmp(cmd, "WRITE") == 0) {
        int n;

        /*
         * Normally the first space after the number separates the arguments.
         * Additional spaces are data. The handout specifically treats
         * "WRITE 6 WORLD" as writing " WORLD" (including its leading space),
         * while "WRITE 5 HELLO" writes "HELLO". Accept both examples:
         * if the text after the separator is one byte short, count that
         * separator itself as the first byte of the requested data.
         */
        if (read_number(&p, &n, 1)) {
            const char *data = p;
            size_t len;

            if (*data == ' ')
                data++;
            len = strlen(data);
            if (len < (size_t)n && *p == ' ' && strlen(p) >= (size_t)n) {
                data = p;
                len = strlen(data);
            }
            if (len < (size_t)n) {
                printf("Error: %d byte%s requested but only %zu provided.\n",
                       n, n == 1 ? "" : "s", len);
                return 1;
            }
            for (int i = 0; i < n; i++) {
                if (!isprint((unsigned char)data[i])) {
                    printf("Error: only printable characters can be written.\n");
                    return 1;
                }
            }
            if (len > (size_t)n)
                printf("Note: extra input after %d byte%s was ignored.\n",
                       n, n == 1 ? "" : "s");
            cmd_write(n, data);
        }
    } else if (strcmp(cmd, "SEEK") == 0) {
        int n;

        if (read_number(&p, &n, 0) && expect_end(p))
            cmd_seek(n);
    } else if (strcmp(cmd, "DIR") == 0) {
        if (expect_end(p))
            cmd_dir();
    } else if (strcmp(cmd, "CD") == 0) {
        char name[32];
        int t2 = next_token(&p, name, sizeof name);

        if (t2 == 0) {
            printf("Usage: CD name\n");
        } else if (t2 < 0 || strlen(name) > MAX_NAME_LEN) {
            printf("Error: names are limited to %d characters.\n", MAX_NAME_LEN);
        } else if (expect_end(p)) {
            cmd_cd(name);
        }
    } else if (strcmp(cmd, "ROOT") == 0) {
        if (expect_end(p))
            cmd_root();
    } else if (strcmp(cmd, "HELP") == 0) {
        print_help();
    } else if (strcmp(cmd, "EXIT") == 0) {
        return 0;
    } else {
        printf("Error: unknown command '%s'. Type HELP for the command list.\n", cmd);
    }
    return 1;
}

/* Read one full line. Returns 0 on EOF, -1 if the line was too long. */
static int read_line(char *buf, size_t size)
{
    size_t len = 0;
    int ch;

    while ((ch = getchar()) != '\n' && ch != EOF) {
        if (len < size - 1)
            buf[len] = (char)ch;
        len++;
    }
    if (ch == EOF && len == 0)
        return 0;

    buf[len < size ? len : size - 1] = '\0';
    if (len >= size)
        return -1;
    if (len > 0 && buf[len - 1] == '\r')
        buf[len - 1] = '\0';
    return 1;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    char line[CMD_BUF];
    size_t entry_size = sizeof sector[0].directory.dir[0];

    /* Verify the disk layout before doing anything else. */
    if (sizeof(int) != 4 || entry_size != 20 || sizeof(union block) != SECTOR_SIZE) {
        fprintf(stderr,
                "Error: incorrect disk layout. int = %zu (need 4), directory entry = %zu "
                "(need 20), union block = %zu (need %d).\n",
                sizeof(int), entry_size, sizeof(union block), SECTOR_SIZE);
        return 1;
    }
    printf("Layout verified: int = %zu, directory entry = %zu, union block = %zu bytes.\n",
           sizeof(int), entry_size, sizeof(union block));

    /* Initialize the root directory, free list and state. */
    memset(sector, 0, sizeof sector);
    initDir(0);
    buildList();
    cwd = 0;
    depth = 0;
    memset(&openFile, 0, sizeof openFile);

    printf("Simulated disk: %d sectors x %d bytes. Type HELP for commands.\n",
           NUM_SECTORS, SECTOR_SIZE);

    for (;;) {
        int status;

        printf("\nfs:");
        print_path();
        printf("> ");
        fflush(stdout);

        status = read_line(line, sizeof line);
        if (status == 0) {
            printf("\n");
            break;
        }
        if (status < 0) {
            printf("Error: command line too long (maximum %d characters).\n", CMD_BUF - 1);
            continue;
        }
        if (!process(line))
            break;
    }

    destroyList();
    printf("Goodbye.\n");
    return 0;
}