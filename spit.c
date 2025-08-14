/*
 * spit – atomically create file from standard input
 *
 * To the extent possible under law, Leah Neukirchen <leah@vuxu.org>
 * has waived all copyright and related or neighboring rights to this work.
 * http://creativecommons.org/publicdomain/zero/1.0/
 */

#define _GNU_SOURCE

#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int bflag;
int eflag;
int nflag;
int vflag;
int xflag;

int mode = -1;
gid_t gid = -1;
uid_t uid = -1;

char tmpname[PATH_MAX];

static char *
stepru(char *dst, char *end, uintmax_t u)
{
	if (dst >= end)
		return end;

	int r = snprintf(dst, end - dst, "%ju", u);
	return r > end - dst ? end : dst + r;
}

static ssize_t
safe_write(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t r = write(fd, buf + off, len - off);
		if (r == -1 && errno == EINTR)
			continue;
		if (r == -1)
			return -1;
		if (r == 0) {  /* can't happen */
			errno = EIO;
			return -1;
		}
		off += r;
	}
	return off;
}

int
safe_rename(const char *old, const char *new)
{
	if (!nflag)
		return rename(old, new);
#ifdef RENAME_NOREPLACE
	if (renameat2(AT_FDCWD, old, AT_FDCWD, new, RENAME_NOREPLACE) < 0) {
		if (errno == EINVAL)
			goto fallback;
		return -1;
	}
fallback:
#endif
	if (access(new, F_OK) == 0) { // racy, but the best we can do
		errno = EEXIST;
		return -1;
	}
	return rename(old, new);
}

int
link_fd(int fd, const char *dest)
{
	int r = linkat(fd, "", AT_FDCWD, dest, AT_EMPTY_PATH);
	if (r < 0 && (errno == ENOENT || errno == EINVAL)) {
		// unprivileged AT_EMPTY_PATH is not supported Kernel <6.10,
		// but linking /proc/self/fd works.
		char fdpath[32];
		snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", fd);
		r = linkat(AT_FDCWD, fdpath, AT_FDCWD, dest, AT_SYMLINK_FOLLOW);
	}
	return r;
}

uint32_t
goodrand()
{
	uint32_t r;
	getentropy(&r, sizeof r);
	return r;
}

void
cleanup(void)
{
	if (*tmpname)
		unlink(tmpname);
}

void
backup(char *dir, char *dest)
{
	if (bflag) {
		char backup[PATH_MAX+1];
		snprintf(backup, sizeof backup, "%s~", dest);
		if (link(dest, backup) < 0) {
			if (errno == ENOENT) {
				return; // target didn't exist, nothing to backup
			} else if (errno == EEXIST) {
				// overwrite old backup
				char tmpbackup[PATH_MAX];
				for (int retries = 10; retries > 0; retries--) {
					snprintf(tmpbackup, sizeof tmpbackup, "%s/.spit%08X~", dir, goodrand());
					if (link(dest, tmpbackup) == 0)
						break;
					if (errno != EEXIST)
						fprintf(stderr, "backup link error: %s\n", strerror(errno));
				}
				if (rename(tmpbackup, backup) < 0) {
					fprintf(stderr, "backup rename error: %s\n", strerror(errno));
					exit(2);
				}
			} else {
				fprintf(stderr, "backup link error: %s\n", strerror(errno));
				exit(2);
			}
		}
	}
}

int
main(int argc, char *argv[])
{
	int c;
	while ((c = getopt(argc, argv, "+beg:m:nu:vx")) != -1) {
		switch (c) {
		case 'b': bflag++; break;
		case 'e': eflag++; break;
		case 'g':
		{
			struct group *grp = getgrnam(optarg);
			if (grp) {
				gid = grp->gr_gid;
			} else {
				gid = 0;
				for (char *s = optarg; *s; s++) {
					if (*s >= '0' && *s <= '9') {
						gid = gid * 10 + (*s - '0');
					} else {
						fprintf(stderr, "unknown group %s\n", optarg);
						exit(3);
					}
				}
			}
			break;
		}
		case 'm':
		{
			mode = 0;
			for (char *s = optarg; *s; s++) {
				if (*s >= '0' && *s <= '7') {
					mode = mode * 8 + (*s - '0');
				} else {
					fprintf(stderr, "invalid mode %s\n", optarg);
					exit(3);
				}

				if (mode > 07777) {
					fprintf(stderr, "invalid mode %s\n", optarg);
					exit(3);
				}
			}
			break;
		}
		case 'n': nflag++; break;
		case 'u':
		{
			struct passwd *passwd = getpwnam(optarg);
			if (passwd) {
				uid = passwd->pw_gid;
			} else {
				uid = 0;
				for (char *s = optarg; *s; s++) {
					if (*s >= '0' && *s <= '9') {
						uid = uid * 10 + (*s - '0');
					} else {
						fprintf(stderr, "unknown user %s\n", optarg);
						exit(3);
					}
				}
			}
			break;
		}
		case 'v': vflag++; break;
		case 'x': xflag++; break;
		case '?':
			goto usage;
		}
	}

	if (xflag ? argc - optind < 2 : argc - optind != 1) {
usage:
		fprintf(stderr, "Usage: spit [-benv] [-m mode] [-u user] [-g group] target < input\n");
		fprintf(stderr, "       spit [-benv] [-m mode] [-u user] [-g group] -x target prog [args ...]\n");
		exit(3);
	}

	char *dir = dirname(strdup(argv[optind]));

	int fd = -1;
	int tmpfile = 0;

#ifdef O_TMPFILE
	tmpfile = 1;
	fd = open(dir, O_TMPFILE | O_WRONLY, 0666);
	if (fd < 0 && (errno == EINVAL || errno == EISDIR || errno == EOPNOTSUPP))
#endif
        {
	        tmpfile = 0;
	        snprintf(tmpname, sizeof tmpname, "%s/.spitXXXXXX", dir);
	        fd = mkstemp(tmpname);
	        atexit(cleanup);
        }

	if (fd < 0) {
		fprintf(stderr, "couldn't create tempfile: %s\n", strerror(errno));
		exit(2);
	}

	if (xflag) {
		pid_t child = fork();
		if (child < 0) {
			fprintf(stderr, "fork error: %s\n", strerror(errno));
			exit(2);
		} else if (child == 0) {
			dup2(fd, 1);
			close(fd);
			execvp(argv[optind + 1], argv + optind + 1);
			_exit(errno == ENOENT ? 127 : 126);
		}

		int wstatus;
		if (waitpid(child, &wstatus, 0) < 0) {
			fprintf(stderr, "waitpid error: %s\n", strerror(errno));
			exit(2);
		}

		if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) != 0) {
			fprintf(stderr, "child returned non-zero exit status: %d\n",
			    WEXITSTATUS(wstatus));
			exit(WEXITSTATUS(wstatus));
		} else if (WTERMSIG(wstatus)) {
			fprintf(stderr, "child exited on signal %d\n",
			    WTERMSIG(wstatus));
			exit(128 + WTERMSIG(wstatus));
		}
	} else {
		ssize_t rd;
		char buf[4*4096];
		while ((rd = read(0, buf, sizeof buf))) {
			if (rd < 0) {
				fprintf(stderr, "read error: %s\n", strerror(errno));
				exit(2);
			}
			ssize_t wr = safe_write(fd, buf, rd);
			if (wr < 0) {
				fprintf(stderr, "write error: %s\n", strerror(errno));
				exit(2);
			}
		}
	}

	if (uid != (uid_t)-1 || gid != (gid_t)-1) {
		if (fchown(fd, uid, gid) < 0) {
			fprintf(stderr, "fchown error: %s\n", strerror(errno));
			exit(2);
		}
	}
	if (mode > 0) {
		if (fchmod(fd, mode) < 0) {
			fprintf(stderr, "fchmod error: %s\n", strerror(errno));
			exit(2);
		}
	}

	if (fdatasync(fd) < 0) {
		fprintf(stderr, "fdatasync error: %s\n", strerror(errno));
		exit(2);
	}

	char *dest = argv[optind];
	char destbuf[PATH_MAX];
	if (eflag) {
		char *t = destbuf;
		char *te = destbuf + sizeof destbuf;

		struct stat st;
		int did_stat = 0;

		for (const char *s = argv[optind]; *s && t < te; s++) {
			if (*s == '%') {
				s++;
				switch (*s) {
				case '%':
					*t++ = '%';
					break;
				case 'i':
					if (!did_stat++)
						fstat(fd, &st);
					t = stepru(t, te, (uintmax_t)st.st_ino);
					break;
				case 's':
					if (!did_stat++)
						fstat(fd, &st);
					t = stepru(t, te, (uintmax_t)st.st_size);
					break;
				case 'm':
				{
					struct timespec ts;
					clock_gettime(CLOCK_REALTIME, &ts);
					t = stepru(t, te, (uintmax_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
				}
					break;
				default:
					*t++ = '%';
					*t++ = *s;
					break;
				}
			} else {
				*t++ = *s;
			}
		}

		dest = destbuf;
	}

	if (tmpfile) {
#ifdef O_TMPFILE
		if (link_fd(fd, dest) < 0) {
			if (errno != EEXIST) {
				fprintf(stderr, "linkat error: %s\n", strerror(errno));
				exit(2);
			}

			if (nflag)
				return 1;

			// we can't use linkat to overwrite :(, so linkat to a
			// temp name and then rename it

			for (int retries = 10; retries > 0; retries--) {
				snprintf(tmpname, sizeof tmpname, "%s/.spit%08X", dir, goodrand());
				if (link_fd(fd, tmpname) == 0)
					break;
				if (errno == EEXIST)
					continue;

				fprintf(stderr, "linkat tmpfile error: %s\n", strerror(errno));
				exit(2);
			}
// XXX too many retries

			backup(dir, dest);

			if (rename(tmpname, dest) < 0) {
				fprintf(stderr, "rename error: %s\n", strerror(errno));
				exit(2);
			}
			*tmpname = 0;
		}
		close(fd);
#endif
	} else {
		close(fd);

		backup(dir, dest);

		if (safe_rename(tmpname, dest) < 0) {
			if (nflag && errno == EEXIST)
				return 1;

			fprintf(stderr, "rename error: %s\n", strerror(errno));
			exit(2);
		}
		*tmpname = 0;
	}

	if (vflag)
		printf("%s\n", dest);

	return 0;
}
