// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads each program of refused.bpf.o alone. The verifier has to refuse it
 * and to name the call.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <bpf/libbpf.h>

static const struct {
	const char *program, *map, *reason;
} cases[] = {
	{ "helper", "ops_helper", "cannot use helper bpf_copy_from_user#" },
	{ "kfunc", "ops_kfunc", "calling kernel function bpf_copy_from_user_str is not allowed" },
	{ "dual", "ops_dual", "calling kernel function bpf_arena_alloc_pages is not allowed" },
};

static int quiet(enum libbpf_print_level level, const char *format, va_list args)
{
	(void)level;
	(void)format;
	(void)args;
	return 0;
}

int main(int argc, char **argv)
{
	static char log[1 << 20];
	size_t i;
	int bad = 0;

	if (argc != 2)
		return 2;
	libbpf_set_print(quiet);
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct bpf_object *object = bpf_object__open_file(argv[1], NULL);
		struct bpf_program *program;
		struct bpf_map *map;
		bool loaded, named;

		if (!object)
			return 2;
		program = bpf_object__find_program_by_name(object, cases[i].program);
		map = bpf_object__find_map_by_name(object, cases[i].map);
		log[0] = 0;
		if (!program || !map || bpf_program__set_autoload(program, true) ||
		    bpf_map__set_autocreate(map, true) ||
		    bpf_program__set_log_buf(program, log, sizeof(log)))
			return 2;
		loaded = !bpf_object__load(object);
		named = strstr(log, cases[i].reason) != NULL;
		if (loaded || !named) {
			printf("FAIL  %s: %s\n%s\n", cases[i].program,
			       loaded ? "loaded" : "refused for another reason", log);
			bad++;
		} else {
			printf("ok    refused: %s\n", cases[i].reason);
		}
		bpf_object__close(object);
	}
	return bad;
}
