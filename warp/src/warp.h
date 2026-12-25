#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

extern const char *warp_prog;

void die(const char *fmt, ...);
void secret_wipe(void *p, size_t n);

/* Ephemeral key bytes. backed is 1 when p is memfd_secret memory, which
 * the kernel removes from the direct map. backed is 0 on the anonymous
 * fallback. fd is -1 in that case.
 */
struct secret_buf {
	unsigned char *p;
	size_t n;
	size_t map_len;
	int fd;
	int backed;
	int fallback_errno;
};

int secret_buf_create(struct secret_buf *b, size_t n);
int secret_buf_fallback(struct secret_buf *b, size_t n);
void secret_buf_free(struct secret_buf *b);
int secret_buf_selftest(void);
void watch_child(pid_t pid);
void *xmalloc(size_t n);
int parse_bounded(const char *text, unsigned long max, unsigned long *out);
int origin_ok(const char *origin);
int fill_random(void *buf, size_t n);
int hex_parse(const char *text, unsigned char *out, size_t len);
void hex_format(const unsigned char *in, size_t len, char *out);
int read_key_file(const char *path, unsigned char key[32]);
int write_hex_file(const char *path, const unsigned char *key, size_t len);
int write_text_file(const char *path, const char *text);
int read_text_file(const char *path, char *buf, size_t cap);
int run_cmd(char *const argv[]);
int write_sysctl(const char *path, const char *value);
int read_line_fd(int fd, char *buf, size_t cap, int timeout_ms);
int write_full(int fd, const void *buf, size_t len);

int x25519_base(unsigned char pub[32], const unsigned char sec[32]);
int x25519_selftest(void);
void key_clamp(unsigned char key[32]);

struct nb {
	unsigned char *b;
	size_t len;
	size_t cap;
};

void nb_init(struct nb *n);
void nb_free(struct nb *n);
void nb_attr(struct nb *n, uint16_t type, const void *data, size_t len);
void nb_attr_u8(struct nb *n, uint16_t type, uint8_t value);
void nb_attr_u16(struct nb *n, uint16_t type, uint16_t value);
void nb_attr_u32(struct nb *n, uint16_t type, uint32_t value);
void nb_attr_str(struct nb *n, uint16_t type, const char *text);
size_t nb_nest(struct nb *n, uint16_t type);
void nb_nest_end(struct nb *n, size_t at);

struct nla_iter {
	const unsigned char *base;
	size_t len;
	size_t off;
};

int nla_next(struct nla_iter *it, uint16_t *type,
	     const unsigned char **data, uint16_t *dlen);

int genl_open(void);
int genl_resolve(int fd, const char *name, uint32_t *family);
int genl_call(int fd, uint32_t family, uint8_t cmd, uint8_t version,
	      uint16_t flags, const struct nb *attrs,
	      unsigned char *rx, size_t rxcap, size_t *rxlen);
int genl_attr(const unsigned char *rx, size_t rxlen, uint16_t want,
	      const unsigned char **data, uint16_t *dlen);

int wg_set_device(const char *ifname, const unsigned char priv[32],
		  unsigned port, const unsigned char peer[32],
		  const char *endpoint, const char *allowed);
int wg_public_key(const char *ifname, unsigned char pub[32]);

int hold_underlay_socket(const char *phys, const char *ip, unsigned port);
int underlay_setup(const char *phys, const char *endpoint_ip, unsigned port,
		   unsigned kern_port, int sock_fd);
int seal_command(const char *command);
int seal_read(char *buf, size_t cap);

int portal_publish(int fd, uint32_t family, const char *origin);
int portal_get(int fd, uint32_t family, char *out, size_t cap);
int portal_submit(int fd, uint32_t family, const char *name, const char *value);
int portal_status(int fd, uint32_t family, unsigned *associated, unsigned *tunnel);
int portal_daemon(const char *origin, int go_fd, int status_fd);
int portal_family(int fd, uint32_t *family);
