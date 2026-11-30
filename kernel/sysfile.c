//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0;

  int trunc = (omode & O_TRUNC) && ip->type == T_FILE;
  iunlock(ip);
  end_op();

  if (trunc) {
    // wlock comes before begin_op, so truncation needs its own op.
    // f holds the reference to ip.
    acquiresleep(&ip->wlock);
    begin_op();
    ilock(ip);
    itrunc(ip);
    iunlock(ip);
    end_op();
    releasesleep(&ip->wlock);
  }

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// Is directory inum a the same as d, or an ancestor of it?
// Returns -1 if d has been removed from the tree.
// Caller holds renamelock and no inode locks.
static int
isancestor(uint a, struct inode *d)
{
  struct inode *ip, *next;

  ip = idup(d);
  for (;;) {
    if (ip->inum == a) {
      iput(ip);
      return 1;
    }
    if (ip->inum == ROOTINO) {
      iput(ip);
      return 0;
    }
    ilock(ip);
    // A removed directory's ".." may name a freed or reused inode. While
    // nlink > 0 and ip is locked, ip can't be removed, so neither can
    // its parent.
    if (ip->nlink == 0 || (next = dirlookup(ip, "..", 0)) == 0) {
      iunlockput(ip);
      return -1;
    }
    iunlockput(ip);
    ip = next;
  }
}

static struct inode *
lookup(struct inode *dp, char *name)
{
  struct inode *ip;

  ilock(dp);
  ip = dirlookup(dp, name, 0);
  iunlock(dp);
  return ip;
}

static int
isdots(char *name)
{
  return namecmp(name, ".") == 0 || namecmp(name, "..") == 0;
}

// Lock order: renamelock, then begin_op, then inode locks with an
// ancestor always before its descendant (as in create, unlink and
// namex). Two unrelated parents are locked by inum; only rename ever
// holds two unrelated directories, and renames are serialized.
uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH], oname[DIRSIZ], nname[DIRSIZ];
  struct inode *odp = 0, *ndp = 0, *ip = 0, *tp = 0;
  struct inode *first, *second, *ip2, *tp2;
  struct dirent de;
  uint ooff, noff, doff;
  int r = -1, dirmove, isdir, mismatch, up, down;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  acquiresleep(&renamelock);
  begin_op();
  if ((odp = nameiparent(old, oname)) == 0 || (ndp = nameiparent(new, nname)) == 0)
    goto out;
  if (isdots(oname) || isdots(nname))
    goto out;

  if ((down = isancestor(odp->inum, ndp)) < 0 ||
      (up = isancestor(ndp->inum, odp)) < 0)
    goto out;
  if (odp == ndp) {
    first = odp;
    second = 0;
  } else if (down || (!up && odp->inum < ndp->inum)) {
    first = odp;
    second = ndp;
  } else {
    first = ndp;
    second = odp;
  }

retry:
  // Look up and check without holding locks, since the ancestor walks
  // must not hold any. renamelock keeps the tree's shape fixed, but
  // unlink/create/link can still change entries, so the lookups are
  // repeated under the locks below.
  if ((ip = lookup(odp, oname)) == 0)
    goto out;
  tp = lookup(ndp, nname);
  if (tp == ip) {
    r = 0;
    goto out;
  }
  // Moving a directory into its own subtree would cut it off from /.
  if (isancestor(ip->inum, ndp))
    goto out;
  // e.g. rename("d/e/f", "d"): the target is an ancestor of the source.
  if (tp && isancestor(tp->inum, odp))
    goto out;

  ilock(first);
  if (second)
    ilock(second);
  if (odp->nlink == 0 || ndp->nlink == 0)
    goto unlockdirs;
  ip2 = dirlookup(odp, oname, &ooff);
  tp2 = dirlookup(ndp, nname, &noff);
  if (ip2 != ip || tp2 != tp) {
    if (ip2)
      iput(ip2);
    if (tp2)
      iput(tp2);
    if (second)
      iunlock(second);
    iunlock(first);
    iput(ip);
    if (tp)
      iput(tp);
    ip = tp = 0;
    // Those iputs may have freed inodes; don't let retries add up in
    // one transaction.
    end_op();
    begin_op();
    goto retry;
  }
  iput(ip2);
  if (tp2)
    iput(tp2);

  // Compare types before holding both: if one is a file it may also be
  // linked inside the other, and unlink locks the directory first.
  ilock(ip);
  isdir = ip->type == T_DIR;
  iunlock(ip);
  if (tp) {
    ilock(tp);
    mismatch = isdir != (tp->type == T_DIR);
    iunlock(tp);
    if (mismatch)
      goto unlockdirs;
  }

  ilock(ip);
  if (tp)
    ilock(tp);

  // Every check comes before the first write; a failure after it
  // would be hard to undo.
  if (tp && tp->type == T_DIR && !isdirempty(tp))
    goto unlockall;
  dirmove = ip->type == T_DIR && odp != ndp;
  if (dirmove && tp == 0 && ndp->nlink >= NLINK_MAX)
    goto unlockall;

  if (tp == 0) {
    // the only step that can fail (disk full), and nothing has changed yet
    if (dirlink(ndp, nname, ip->inum) < 0)
      goto unlockall;
  } else {
    // Overwrite in place so the name new never disappears.
    memset(&de, 0, sizeof(de));
    strncpy(de.name, nname, DIRSIZ);
    de.inum = ip->inum;
    if (writei(ndp, 0, (uint64)&de, noff, sizeof(de)) != sizeof(de))
      panic("rename: writei");
    tp->nlink--;
    iupdate(tp);
    if (tp->type == T_DIR)
      ndp->nlink--; // tp's ".."
  }

  memset(&de, 0, sizeof(de));
  if (writei(odp, 0, (uint64)&de, ooff, sizeof(de)) != sizeof(de))
    panic("rename: writei");

  if (dirmove) {
    if ((ip2 = dirlookup(ip, "..", &doff)) == 0)
      panic("rename: no ..");
    iput(ip2);
    memset(&de, 0, sizeof(de));
    strncpy(de.name, "..", DIRSIZ);
    de.inum = ndp->inum;
    if (writei(ip, 0, (uint64)&de, doff, sizeof(de)) != sizeof(de))
      panic("rename: writei");
    odp->nlink--;
    ndp->nlink++;
  }
  if (ip->type == T_DIR) {
    iupdate(odp);
    iupdate(ndp);
  }
  r = 0;

unlockall:
  if (tp)
    iunlock(tp);
  iunlock(ip);
unlockdirs:
  if (second)
    iunlock(second);
  iunlock(first);
out:
  // iput(tp) may free the replaced inode; that must be in this transaction.
  if (tp)
    iput(tp);
  if (ip)
    iput(ip);
  if (odp)
    iput(odp);
  if (ndp)
    iput(ndp);
  end_op();
  releasesleep(&renamelock);
  return r;
}
