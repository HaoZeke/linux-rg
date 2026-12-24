/* N threads that only compute. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
static void *spin(void *arg) {
	unsigned long long n = (unsigned long)arg;
	for (;;) { n++; __asm__ volatile("" : "+r"(n)); }
	return NULL;
}
int main(int argc, char **argv) {
	int n = argc > 1 ? atoi(argv[1]) : 4, i;
	pthread_t thread;
	if (n < 1) return 2;
	for (i = 1; i < n; i++)
		if (pthread_create(&thread, NULL, spin, (void *)(unsigned long)i)) return 1;
	spin(0);
}
