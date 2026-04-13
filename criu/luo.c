#include "servicefd.h"
#include <linux/liveupdate.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <string.h>
#include <unistd.h>

#include "luo.h"
#include "common/list.h"
#include "int.h"
#include "cr_options.h"
#include "log.h"

#define LUO_DEVICE "/dev/liveupdate"

/*
 * We'll have an array of memfd name to token mappings that itself is backed by a memfd so that at restore time we can get the token for the memfd that corresponds to a file name
 */
#define MAX_MEMFD_NAME 244

struct memfds {
	u64 token;
	int fd; /* Note: not stable across dump/restore. Must be updated during restore */
	char name[MAX_MEMFD_NAME];
};

/*
 * TODO: this could be made dynamic by just ftruncate'ing the memfd and re-mmap'ing
 */
#define MEMFD_TABLE_NENTRIES 32
#define MEMFD_TABLE_SIZE (MEMFD_TABLE_NENTRIES * sizeof(struct memfds))

#define MEMFD_TABLE_TOKEN 1

static struct memfds *memfd_table = NULL;

/*
 * inserts fd and corresponding name into table and return new entry
 */
static struct memfds *insert_memfd(const char *name, int mfd)
{
	struct memfds *entry = memfd_table;
	u64 last_token = 0;
	while (entry->token != 0) {
		last_token = entry->token;
		entry++;
	}
	strncpy(entry->name, name, MAX_MEMFD_NAME - 1);
	entry->token = last_token + 1;
	entry->fd = mfd;

	return entry;
}

/*
 * return entry if memfd with name was found, else NULL
 */
static struct memfds *find_memfd(const char *name)
{
	struct memfds *entry = memfd_table;
	pr_debug("Searching for %s (memfd_table=%p)\n", name, memfd_table);
	while (entry->token != 0) {
		pr_debug("Current token = %lu\n", entry->token);
		pr_debug("Iterating on %s (%p) with token = %lu\n", entry->name, entry, entry->token);
		if (strncmp(entry->name, name, MAX_MEMFD_NAME) == 0) {
			return entry;
		}
		entry++;
		pr_debug("need another try (&entry->token = %p)\n", &entry->token);
	}
	return ERR_PTR(-ENOENT);
}

static void print_memfd_mapping(void)
{
	struct memfds *entry = memfd_table;
	while (entry->token != 0) {
		pr_debug("MemFD: %32s %d (token:%lu)\n", entry->name, entry->fd, entry->token);
		entry++;
	}
}

static int init_dump(void)
{
	const char *table_name = "memfd_table";
	struct memfds *entry;
	int ret = 0;
	int mfd = memfd_create(table_name, 0);
	if (mfd < 0)
		return mfd;

	if ((ret = ftruncate(mfd, MEMFD_TABLE_SIZE)) != 0) {
		goto out;
	}
	memfd_table = mmap(NULL, MEMFD_TABLE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (memfd_table == MAP_FAILED) {
		ret = -errno;
		goto out;
	}

	memset(memfd_table, 0, MEMFD_TABLE_SIZE);

	if (IS_ERR_OR_NULL(entry = insert_memfd(table_name, mfd))) {
		pr_err("Failed to insert memfd table memfd into memfd table\n");
		ret = PTR_ERR(entry);
		goto out_unmap;
	}

	BUG_ON(entry->token != MEMFD_TABLE_TOKEN);

	return 0;
out_unmap:
	munmap(memfd_table, MEMFD_TABLE_SIZE);
out:
	close(mfd);
	return ret;
}

static int init_restore(void)
{
	struct liveupdate_ioctl_retrieve_session retrieve_session_arg = { .size = sizeof(retrieve_session_arg) };
	struct liveupdate_session_retrieve_fd retrieve_fd_arg = { .size = sizeof(retrieve_fd_arg) };
	struct memfds *entry;
	int session_fd;
	int ret = 0;
	int luo_fd = open(LUO_DEVICE, O_RDWR);
	if (luo_fd < 0) {
		pr_err("Failed to open /dev/liveupdate (%d)\n", luo_fd);
		ret = luo_fd;
		goto out;
	}

	strncpy((char*)retrieve_session_arg.name, opts.luo_session, LIVEUPDATE_SESSION_NAME_LENGTH - 1);
	if (ioctl(luo_fd, LIVEUPDATE_IOCTL_RETRIEVE_SESSION, &retrieve_session_arg) < 0) {
		pr_err("Failed to start retrieve liveupdate session\n");
		ret = -errno;
		goto out_liveupdate;
	}

	session_fd = retrieve_session_arg.fd;
	if ((session_fd = install_service_fd(LUO_SESSION_FD, session_fd)) < 0) {
		ret = session_fd;
		pr_err("LUO: Failed to install Service FD\n");
		/* session_fd is closed already in case of failure */
		goto out_liveupdate;
	}

	retrieve_fd_arg.token = MEMFD_TABLE_TOKEN;
	if ((ret = ioctl(session_fd, LIVEUPDATE_SESSION_RETRIEVE_FD, &retrieve_fd_arg)) < 0) {
		pr_err("Failed to retrieve memfd table fd\n");
		goto out_session;
	}
	memfd_table = mmap(NULL, MEMFD_TABLE_SIZE, PROT_WRITE, MAP_SHARED, retrieve_fd_arg.fd, 0);
	close(retrieve_fd_arg.fd);
	if (memfd_table == MAP_FAILED) {
		pr_err("Failed to map memfd table fd\n");
		ret = -1;
		goto out_session;
	}
	
	entry = memfd_table;
	++entry; /* first entry (memfd table) already recovered */

	while (entry->token != 0) {
		entry->fd = 0;
		entry++;
	}

	print_memfd_mapping();

	return 0;

out_session:
	close(session_fd);
out_liveupdate:
	close(luo_fd);
out:
	return ret;
}

int luo_init(bool is_restore)
{
	if (is_restore) {
		return init_restore();
	} else {
		return init_dump();
	}
}

int luo_open_memfd(char *name, unsigned long oflags)
{
	struct memfds *entry = NULL;

	if (oflags & O_CREAT) {
		/* dumping */
		int mfd = memfd_create(name, 0);
		if (IS_ERR_OR_NULL(entry = insert_memfd(name, mfd))) {
			close(mfd);
			return PTR_ERR(entry);
		}
		/*
		 * caller closes the fd but we need to keep it open to not free the data
		 * Hence, give out a duplicate that can safely be closed.
		 */
		return dup(mfd);
	} else {
		/* restoring */
		struct liveupdate_session_retrieve_fd retrieve_fd_arg;
		int session_fd;
		int ret = 0;

		if (IS_ERR_OR_NULL(entry = find_memfd(name))) {
			return PTR_ERR(entry);
		}

		retrieve_fd_arg.size = sizeof(retrieve_fd_arg);
		retrieve_fd_arg.token = entry->token;

		session_fd = get_service_fd(LUO_SESSION_FD);

		if (ioctl(session_fd, LIVEUPDATE_SESSION_RETRIEVE_FD, &retrieve_fd_arg) < 0) {
			ret = -errno;
			pr_perror("Failed to retrieve fd %d (%s)\n", entry->fd, entry->name);
			return ret;
		}
		entry->fd = retrieve_fd_arg.fd;
		if ((ret = lseek(entry->fd, 0, SEEK_SET)) < 0) {
			pr_err("Failed to seek memfd %d ('%s') back to beginning\n", entry->fd, entry->name);
			close(entry->fd);
			return ret;
		}

		return entry->fd;
	}
}

/*
 * temporary hack: keep a fork running that has the liveupdate session fd open so that the preserved memory isn't freed
 */
static int fork_after_preserve(void)
{
	int pid = fork();
	if (pid < 0)
		return pid;

	if (pid > 0) {
		return 0;
	}

	/* Detach from terminal so closing the window doesn't kill us */
	if (setsid() < 0)
		return -1;

	close(STDIN_FILENO);
	close(STDOUT_FILENO);
	close(STDERR_FILENO);

	/* Change dir to root to avoid locking filesystems */
	if (chdir("/") < 0)
		return -1;

	while (1)
		sleep(60);

}

static int preserve_memfds(void)
{
	struct liveupdate_ioctl_create_session create_arg = { .size = sizeof(create_arg) };
	struct liveupdate_session_preserve_fd preserve_arg = { .size = sizeof(preserve_arg) };
	struct memfds *entry = memfd_table;
	int luo_fd, session_fd;

	luo_fd = open(LUO_DEVICE, O_RDWR);
	if (luo_fd < 0) {
		return luo_fd;
	}

	strncpy((char*)create_arg.name, opts.luo_session, LIVEUPDATE_SESSION_NAME_LENGTH-1);

	if (ioctl(luo_fd, LIVEUPDATE_IOCTL_CREATE_SESSION, &create_arg) < 0) {
		pr_perror("Failed to create luo session\n");
		return -errno;
	}

	session_fd = create_arg.fd;

	print_memfd_mapping();

	while (entry->token != 0) {
		pr_debug("preserving fd %d (%s)\n", entry->fd, entry->name);

		preserve_arg.fd = entry->fd;
		preserve_arg.token = entry->token;
		if (ioctl(session_fd, LIVEUPDATE_SESSION_PRESERVE_FD, &preserve_arg) < 0) {
			pr_err("Failed to preserve file descriptor %d (%d) name=%s\n", entry->fd, errno, entry->name);
			return -errno;
		}
		close(entry->fd);
		entry->fd = 0;
		entry++;
	}

	munmap(memfd_table, MEMFD_TABLE_SIZE);

	if (fork_after_preserve() < 0) {
		pr_err("Forking failed\n");
		return -1;
	}
	return 0;
}

int luo_finalize(bool is_restore)
{
	if (is_restore) {
		int ret;
		int session_fd = get_service_fd(LUO_SESSION_FD);
		struct liveupdate_session_finish finish_arg = { .size = sizeof(finish_arg) };

		if (ioctl(session_fd, LIVEUPDATE_SESSION_FINISH, &finish_arg) < 0) {
			pr_err("Failed to finish liveupdate session\n");
			ret = -errno;
			return ret;
		}

		close_service_fd(LUO_SESSION_FD);
		return 0;
	}
	return preserve_memfds();
}

