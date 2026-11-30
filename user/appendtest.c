// appendtest: O_APPEND writes larger than one filewrite chunk must
// land as one contiguous piece.
// usage: appendtest [rounds]
//
// Each record is a run of one letter ending in '\n'. Large records are
// BIG bytes ('A', 'B'); small ones are SMALL bytes ('s'). Parsing the
// file record by record finds any record that another append split.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#define BIG   9000 // about three filewrite chunks, not block aligned
#define SMALL 16
#define NBIG  10
#define NSMALL 400
#define HDR   4096 // region an ordinary writer keeps rewriting
#define NGROW 12

static char *file = "apt_f";
static char rec[BIG];

static int
appender(char c, int len, int count)
{
  int fd = open(file, O_WRONLY | O_APPEND);
  if (fd < 0)
    return 1;
  memset(rec, c, len);
  rec[len - 1] = '\n';
  for (int i = 0; i < count; i++) {
    if (write(fd, rec, len) != len) {
      close(fd);
      return 1;
    }
  }
  close(fd);
  return 0;
}

// Rewrite the first HDR bytes over and over without O_APPEND, so plain
// writes to the same inode race with the appends.
static int
overwriter(int count)
{
  memset(rec, 'h', HDR);
  for (int i = 0; i < count; i++) {
    int fd = open(file, O_WRONLY);
    if (fd < 0 || write(fd, rec, HDR) != HDR)
      return 1;
    close(fd);
  }
  return 0;
}

static int
lenof(char c)
{
  return c == 's' ? SMALL : BIG;
}

// Parse records from offset start; return 0 if every record is whole
// and the counts match.
static int
check(char *name, int start, int na, int nb, int ns)
{
  struct stat st;
  int want = start + (na + nb) * BIG + ns * SMALL;
  if (stat(file, &st) < 0 || st.size != want) {
    printf("%s: FAIL size %d, want %d\n", name, (int)st.size, want);
    return 1;
  }
  char *buf = malloc(want);
  if (buf == 0) {
    printf("%s: malloc failed\n", name);
    return 1;
  }
  int fd = open(file, O_RDONLY), n = 0, r;
  while (fd >= 0 && n < want && (r = read(fd, buf + n, want - n)) > 0)
    n += r;
  close(fd);
  if (n != want) {
    printf("%s: FAIL read %d of %d bytes\n", name, n, want);
    free(buf);
    return 1;
  }

  int count[3] = {0, 0, 0}, bad = 0;
  for (int p = start; p < want && !bad;) {
    char c = buf[p];
    if (c != 'A' && c != 'B' && c != 's') {
      printf("%s: FAIL unexpected byte '%c' at %d\n", name, c, p);
      bad = 1;
      break;
    }
    int len = lenof(c), j = 0;
    while (j < len - 1 && p + j < want && buf[p + j] == c)
      j++;
    if (j != len - 1 || p + j >= want || buf[p + j] != '\n') {
      printf("%s: FAIL record '%c' at offset %d split after %d of %d bytes\n",
             name, c, p, j, len);
      bad = 1;
      break;
    }
    count[c == 'A' ? 0 : c == 'B' ? 1 : 2]++;
    p += len;
  }
  free(buf);
  if (!bad && (count[0] != na || count[1] != nb || count[2] != ns)) {
    printf("%s: FAIL counts A=%d B=%d s=%d, want %d %d %d\n", name,
           count[0], count[1], count[2], na, nb, ns);
    bad = 1;
  }
  return bad;
}

static int
reset(int size)
{
  unlink(file);
  int fd = open(file, O_CREATE | O_WRONLY);
  if (fd < 0)
    return -1;
  memset(rec, 'h', size);
  if (size > 0 && write(fd, rec, size) != size) {
    close(fd);
    return -1;
  }
  close(fd);
  return 0;
}

// Run one test: fork a child per role and wait for all of them.
static int
run(char *name, int start, char *roles)
{
  int nproc = strlen(roles), failed = 0, st;
  if (reset(start) < 0) {
    printf("%s: cannot create %s\n", name, file);
    return 1;
  }
  for (int i = 0; i < nproc; i++) {
    int pid = fork();
    if (pid < 0) {
      printf("%s: fork failed\n", name);
      return 1;
    }
    if (pid == 0) {
      char r = roles[i];
      if (r == 'h')
        exit(overwriter(NBIG * 4));
      exit(appender(r, lenof(r), r == 's' ? NSMALL : NBIG));
    }
  }
  for (int i = 0; i < nproc; i++) {
    if (wait(&st) < 0) {
      printf("%s: wait failed\n", name);
      return 1;
    }
    if (st != 0) {
      printf("%s: FAIL a child exited with status %d\n", name, st);
      failed = 1;
    }
  }
  int na = 0, nb = 0, ns = 0;
  for (int i = 0; i < nproc; i++) {
    na += roles[i] == 'A' ? NBIG : 0;
    nb += roles[i] == 'B' ? NBIG : 0;
    ns += roles[i] == 's' ? NSMALL : 0;
  }
  if (!failed)
    failed = check(name, start, na, nb, ns);
  if (!failed)
    printf("%s: OK\n", name);
  unlink(file);
  return failed;
}

// A reader shares the appender's descriptor, and with it the offset.
static int
shared_reader(void)
{
  char *name = "shared_reader";
  int st, bad = 0;

  if (reset(0) < 0)
    return 1;
  int fd = open(file, O_RDWR | O_APPEND);
  if (fd < 0)
    return 1;
  int pid = fork();
  if (pid < 0)
    return 1;
  if (pid == 0) {
    char b[64];
    for (;;)
      read(fd, b, sizeof(b));
  }
  memset(rec, 'A', BIG);
  rec[BIG - 1] = '\n';
  for (int i = 0; i < NBIG * 2; i++)
    if (write(fd, rec, BIG) != BIG)
      bad = 1;
  close(fd);
  kill(pid);
  wait(&st);
  if (bad)
    printf("%s: FAIL write\n", name);
  else
    bad = check(name, 0, NBIG * 2, 0, 0);
  if (!bad)
    printf("%s: OK\n", name);
  unlink(file);
  return bad;
}

// A plain writer extends the file while another process appends. Its
// offset only moves forward, so nothing may overwrite what it wrote.
static int
plain_grows(void)
{
  char *name = "plain_grows";
  int st, bad = 0;

  if (reset(0) < 0)
    return 1;
  int pid = fork();
  if (pid < 0)
    return 1;
  if (pid == 0)
    exit(appender('A', BIG, NBIG));
  int fd = open(file, O_WRONLY);
  memset(rec, 'p', BIG);
  for (int i = 0; i < NGROW; i++)
    if (write(fd, rec, BIG) != BIG)
      bad = 1;
  close(fd);
  wait(&st);
  if (bad || st != 0) {
    printf("%s: FAIL write\n", name);
    return 1;
  }
  fd = open(file, O_RDONLY);
  int lost = 0, r;
  for (int n = 0; n < NGROW * BIG; n += r) {
    int want = NGROW * BIG - n < BIG ? NGROW * BIG - n : BIG;
    if ((r = read(fd, rec, want)) <= 0)
      break;
    for (int i = 0; i < r; i++)
      lost += rec[i] != 'p';
  }
  close(fd);
  unlink(file);
  if (lost) {
    printf("%s: FAIL appends overwrote %d bytes\n", name, lost);
    return 1;
  }
  printf("%s: OK\n", name);
  return 0;
}

int
main(int argc, char *argv[])
{
  int rounds = 1, failures = 0;
  if (argc > 2) {
    fprintf(2, "usage: appendtest [rounds]\n");
    exit(1);
  }
  if (argc == 2 && (rounds = atoi(argv[1])) <= 0) {
    fprintf(2, "appendtest: rounds must be a positive number\n");
    exit(1);
  }
  for (int i = 0; i < rounds; i++) {
    printf("round %d\n", i + 1);
    failures += run("big_big", 0, "AB");
    failures += run("big_small", 0, "As");
    failures += run("big_plain_writer", HDR, "Ash");
    failures += shared_reader();
    failures += plain_grows();
  }
  if (failures == 0)
    printf("appendtest: ALL TESTS PASSED\n");
  else
    printf("appendtest: %d FAILURE(S)\n", failures);
  exit(failures != 0);
}
