/* Calibrate Linux native attempt accounting on an unchanged tree. */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char** argv)
{
	int fd;
	void* mapping;

	puts("saveapi BEGIN probe");
	fflush(stdout);
	puts("saveapi GET probe");
	fflush(stdout);
	if (argc == 2)
	{
		fd = open(".", O_RDONLY);
		if (fd < 0 || fchdir(fd) || close(fd))
			return 1;
	}
	(void)argv;
	if (mkdir("probe/disposable", 0700) || rmdir("probe/disposable") ||
		mkdir("probe", 0700) == 0)
		return 1;
	fd = open("probe/disposable", O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0 || write(fd, "x", 1) != 1)
		return 1;
	mapping = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mapping == MAP_FAILED || munmap(mapping, 1) || close(fd) ||
		rename("probe/disposable", "prior/disposable") ||
		rename("prior/disposable", "probe/disposable") ||
		unlink("probe/disposable") ||
		open("probe/missing/disposable", O_WRONLY | O_CREAT, 0600) >= 0)
		return 1;
	puts("saveapi END probe");
	return 0;
}
