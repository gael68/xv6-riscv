// renamecrash: crash-consistency test for rename.
// usage: renamecrash setup | run | check
//
// "run" renames a file, moves a directory back and forth, and replaces
// an existing file, forever.
// Kill QEMU while it runs, reboot on the same fs.img, and "check"
// verifies the disk shows exactly one name for each, never both or
// neither, with consistent ".." entries and link counts.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

static int
exists(char *path, struct stat *st)
{
  return stat(path, st) == 0;
}

static int
newfile(char *path)
{
  int fd = open(path, O_CREATE | O_TRUNC | O_WRONLY);
  if (fd < 0 || write(fd, "T", 1) != 1)
    return -1;
  return close(fd);
}

static int
setup(void)
{
  if (mkdir("rc_p1") < 0 || mkdir("rc_p2") < 0 || mkdir("rc_p1/d") < 0)
    return 1;
  int fd = open("rc_f0", O_CREATE | O_WRONLY);
  if (fd < 0 || write(fd, "payload", 7) != 7)
    return 1;
  close(fd);
  if (newfile("rc_t") < 0)
    return 1;
  fd = open("rc_p1/d/in", O_CREATE | O_WRONLY);
  if (fd < 0 || write(fd, "x", 1) != 1)
    return 1;
  close(fd);
  printf("setup done\n");
  return 0;
}

// Start from whichever names an earlier crash left on disk.
static int
run(void)
{
  struct stat st;
  char *f[2] = {"rc_f0", "rc_f1"}, *d[2] = {"rc_p1/d", "rc_p2/d"};
  int fi = exists("rc_f0", &st) ? 0 : 1, di = exists("rc_p1/d", &st) ? 0 : 1;

  printf("running\n");
  for (;;) {
    if (rename(f[fi], f[!fi]) < 0 || rename(d[di], d[!di]) < 0 ||
        newfile("rc_n") < 0 || rename("rc_n", "rc_t") < 0) {
      printf("run: rename failed\n");
      return 1;
    }
    fi = !fi;
    di = !di;
  }
}

static int
check(void)
{
  struct stat s0, s1, d1, d2, p1, p2, up, in;
  char buf[8];
  int bad = 0;

  int f0 = exists("rc_f0", &s0), f1 = exists("rc_f1", &s1);
  if (f0 + f1 != 1) {
    printf("check: FAIL file has %d names\n", f0 + f1);
    bad = 1;
  } else {
    char *name = f0 ? "rc_f0" : "rc_f1";
    struct stat *s = f0 ? &s0 : &s1;
    int fd = open(name, O_RDONLY);
    if (s->nlink != 1 || fd < 0 || read(fd, buf, 7) != 7 || memcmp(buf, "payload", 7) != 0) {
      printf("check: FAIL %s nlink %d or bad contents\n", name, s->nlink);
      bad = 1;
    }
    close(fd);
  }

  // rc_t is replaced over and over, so it must always exist and be whole.
  struct stat t, n;
  int fd = open("rc_t", O_RDONLY);
  if (fd < 0 || fstat(fd, &t) < 0 || t.nlink != 1 || t.size != 1 ||
      read(fd, buf, 1) != 1 || buf[0] != 'T' ||
      (exists("rc_n", &n) && n.ino == t.ino)) {
    printf("check: FAIL rc_t\n");
    bad = 1;
  }
  close(fd);

  int in1 = exists("rc_p1/d", &d1), in2 = exists("rc_p2/d", &d2);
  if (in1 + in2 != 1) {
    printf("check: FAIL directory has %d names\n", in1 + in2);
    bad = 1;
  } else if (stat("rc_p1", &p1) < 0 || stat("rc_p2", &p2) < 0) {
    printf("check: FAIL parents missing\n");
    bad = 1;
  } else {
    char *dotdot = in1 ? "rc_p1/d/.." : "rc_p2/d/..";
    struct stat *parent = in1 ? &p1 : &p2, *other = in1 ? &p2 : &p1;
    if (stat(dotdot, &up) < 0 || up.ino != parent->ino) {
      printf("check: FAIL %s points to the wrong parent\n", dotdot);
      bad = 1;
    }
    if (parent->nlink != 2 || other->nlink != 1) {
      printf("check: FAIL parent nlinks %d and %d, want 2 and 1\n",
             parent->nlink, other->nlink);
      bad = 1;
    }
    if (stat(in1 ? "rc_p1/d/in" : "rc_p2/d/in", &in) < 0) {
      printf("check: FAIL directory contents lost\n");
      bad = 1;
    }
  }
  printf("check: %s (file %s, dir in %s)\n", bad ? "FAIL" : "OK",
         f0 ? "rc_f0" : "rc_f1", in1 ? "rc_p1" : "rc_p2");
  return bad;
}

int
main(int argc, char *argv[])
{
  if (argc != 2) {
    fprintf(2, "usage: renamecrash setup | run | check\n");
    exit(1);
  }
  if (strcmp(argv[1], "setup") == 0)
    exit(setup());
  if (strcmp(argv[1], "run") == 0)
    exit(run());
  if (strcmp(argv[1], "check") == 0)
    exit(check());
  fprintf(2, "usage: renamecrash setup | run | check\n");
  exit(1);
}
