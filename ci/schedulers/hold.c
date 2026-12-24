/* Keeps the frame file resident so a late frame is not a page fault. */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
int main(int argc, char **argv) {
	int fd; struct stat st; void *pages;
	if (argc != 2) return 2;
	fd = open(argv[1], O_RDONLY);
	if (fd < 0 || fstat(fd, &st) || !st.st_size) return 1;
	pages = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	if (pages == MAP_FAILED || mlock(pages, st.st_size)) return 1;
	for (;;) pause();
}
