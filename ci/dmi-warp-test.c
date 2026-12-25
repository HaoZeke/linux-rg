// SPDX-License-Identifier: 0BSD
/*
 * Guest verification helper for opt-in DMI/SMBIOS profile for userspace.
 *
 *   dmi-warp-test default
 *	Verify stock firmware (QEMU/Bochs/SeaBIOS) DMI/SMBIOS is intact when
 *	neither dmi_profile= nor dmi_warp= is active.
 *   dmi-warp-test profile <generic|pc>
 *	Verify /sys/class/dmi/id attributes, smbios_entry_point, the raw DMI
 *	table, and /sys/firmware/dmi/entries match the requested synthetic
 *	profile with valid SMBIOS 3.0 checksum/structure and zero host or
 *	hypervisor strings leaking.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct expected_profile {
	const char *name;
	const char *bios_vendor;
	const char *bios_version;
	const char *bios_date;
	const char *bios_release;
	const char *sys_vendor;
	const char *product_name;
	const char *product_version;
	const char *product_serial;
	const char *product_uuid_str;
	uint8_t product_uuid[16];
	const char *product_sku;
	const char *product_family;
	const char *board_vendor;
	const char *board_name;
	const char *board_version;
	const char *board_serial;
	const char *board_asset_tag;
	const char *chassis_vendor;
	const char *chassis_type_str;
	uint8_t chassis_type;
	const char *chassis_version;
	const char *chassis_serial;
	const char *chassis_asset_tag;
};

static const struct expected_profile profiles[] = {
	{
		.name = "generic",
		.bios_vendor = "Generic BIOS",
		.bios_version = "1.0.0",
		.bios_date = "01/01/2025",
		.bios_release = "1.0",
		.sys_vendor = "Generic",
		.product_name = "Generic System",
		.product_version = "1.0",
		.product_serial = "00000000",
		.product_uuid_str = "00000000-0000-4000-8000-000000000001",
		.product_uuid = {
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
			0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
		},
		.product_sku = "GENERIC-01",
		.product_family = "Generic",
		.board_vendor = "Generic",
		.board_name = "Generic Board",
		.board_version = "1.0",
		.board_serial = "00000000",
		.board_asset_tag = "None",
		.chassis_vendor = "Generic",
		.chassis_type_str = "3",
		.chassis_type = 3,
		.chassis_version = "1.0",
		.chassis_serial = "00000000",
		.chassis_asset_tag = "None",
	},
	{
		.name = "pc",
		.bios_vendor = "PC Firmware",
		.bios_version = "1.0.0",
		.bios_date = "01/01/2025",
		.bios_release = "1.0",
		.sys_vendor = "Generic PC",
		.product_name = "Desktop PC",
		.product_version = "1.0",
		.product_serial = "PC000000",
		.product_uuid_str = "00000000-0000-4000-8000-000000000002",
		.product_uuid = {
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
			0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
		},
		.product_sku = "PC-DESKTOP-01",
		.product_family = "Desktop",
		.board_vendor = "Generic PC",
		.board_name = "Desktop Mainboard",
		.board_version = "1.0",
		.board_serial = "MB000000",
		.board_asset_tag = "None",
		.chassis_vendor = "Generic PC",
		.chassis_type_str = "3",
		.chassis_type = 3,
		.chassis_version = "1.0",
		.chassis_serial = "CH000000",
		.chassis_asset_tag = "None",
	},
};

static const char *const forbidden_tokens[] = {
	"qemu",
	"bochs",
	"seabios",
	"edk ii",
	"ovmf",
	"kvm",
	"vmware",
	"virtualbox",
	"xen",
	"thinkpad",
	"lenovo",
	"dell",
	"i440fx",
	"q35",
	"ich9",
};

static ssize_t read_file_all(const char *path, uint8_t *buf, size_t cap)
{
	int fd;
	size_t total = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	while (total < cap) {
		ssize_t n = read(fd, buf + total, cap - total);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	close(fd);
	return (ssize_t)total;
}

static int read_sysfs_line(const char *path, char *out, size_t cap)
{
	ssize_t n = read_file_all(path, (uint8_t *)out, cap - 1);

	if (n < 0)
		return -1;
	out[n] = '\0';
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	return 0;
}

static const char *find_forbidden_ci(const uint8_t *buf, size_t len)
{
	size_t t, i, j;

	for (t = 0; t < sizeof(forbidden_tokens) / sizeof(forbidden_tokens[0]); t++) {
		const char *tok = forbidden_tokens[t];
		size_t tlen = strlen(tok);

		if (tlen > len)
			continue;
		for (i = 0; i + tlen <= len; i++) {
			for (j = 0; j < tlen; j++) {
				if (tolower((unsigned char)buf[i + j]) !=
				    (unsigned char)tok[j])
					break;
			}
			if (j == tlen)
				return tok;
		}
	}
	return NULL;
}

static int contains_ci(const uint8_t *buf, size_t len, const char *needle)
{
	size_t nlen = strlen(needle);
	size_t i, j;

	if (nlen == 0 || nlen > len)
		return 0;
	for (i = 0; i + nlen <= len; i++) {
		for (j = 0; j < nlen; j++) {
			if (tolower((unsigned char)buf[i + j]) !=
			    tolower((unsigned char)needle[j]))
				break;
		}
		if (j == nlen)
			return 1;
	}
	return 0;
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p)
{
	return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static const char *smbios_str(const uint8_t *entry, size_t entry_len,
			      uint8_t fmt_len, uint8_t idx)
{
	const uint8_t *p = entry + fmt_len;
	const uint8_t *end = entry + entry_len;

	if (idx == 0)
		return "";
	while (--idx > 0 && p < end && *p) {
		while (p < end && *p)
			p++;
		if (p < end)
			p++;
	}
	if (p >= end || !*p)
		return NULL;
	return (const char *)p;
}

static int check_raw_str(const char *label, const uint8_t *entry,
			 size_t entry_len, uint8_t fmt_len, uint8_t idx,
			 const char *want)
{
	const char *s = smbios_str(entry, entry_len, fmt_len, idx);

	if (!s) {
		fprintf(stderr, "reason: raw %s string (idx %u) missing\n",
			label, idx);
		return 1;
	}
	if (strcmp(s, want) != 0) {
		fprintf(stderr, "reason: raw %s='%s' expected '%s'\n",
			label, s, want);
		return 1;
	}
	return 0;
}

static int check_id_field(const char *name, const char *want)
{
	char path[128];
	char got[256];

	snprintf(path, sizeof(path), "/sys/class/dmi/id/%s", name);
	if (read_sysfs_line(path, got, sizeof(got)) != 0) {
		fprintf(stderr, "reason: missing %s\n", path);
		return 1;
	}
	if (strcmp(got, want) != 0) {
		fprintf(stderr, "reason: %s='%s' expected '%s'\n",
			name, got, want);
		return 1;
	}
	return 0;
}

static int check_default(void)
{
	char sys_vendor[256], product_name[256], bios_vendor[256];
	uint8_t ep[64], dmi[65536];
	ssize_t ep_len, dmi_len;

	if (read_sysfs_line("/sys/class/dmi/id/sys_vendor", sys_vendor,
			    sizeof(sys_vendor)) != 0 ||
	    read_sysfs_line("/sys/class/dmi/id/product_name", product_name,
			    sizeof(product_name)) != 0 ||
	    read_sysfs_line("/sys/class/dmi/id/bios_vendor", bios_vendor,
			    sizeof(bios_vendor)) != 0) {
		fprintf(stderr, "reason: default DMI id files missing\n");
		return 1;
	}

	if (strcmp(sys_vendor, "Generic") == 0 ||
	    strcmp(sys_vendor, "Generic PC") == 0 ||
	    strcmp(bios_vendor, "Generic BIOS") == 0 ||
	    strcmp(bios_vendor, "PC Firmware") == 0) {
		fprintf(stderr,
			"reason: default boot unexpectedly exposed synthetic DMI (%s / %s)\n",
			sys_vendor, bios_vendor);
		return 1;
	}

	ep_len = read_file_all("/sys/firmware/dmi/tables/smbios_entry_point",
			       ep, sizeof(ep));
	dmi_len = read_file_all("/sys/firmware/dmi/tables/DMI",
				dmi, sizeof(dmi));
	if (ep_len <= 0 || dmi_len <= 0) {
		fprintf(stderr, "reason: default SMBIOS table files missing\n");
		return 1;
	}

	if (!contains_ci(dmi, (size_t)dmi_len, "qemu") &&
	    !contains_ci(dmi, (size_t)dmi_len, "bochs") &&
	    !contains_ci(dmi, (size_t)dmi_len, "seabios")) {
		fprintf(stderr,
			"reason: default raw DMI table lacks QEMU/Bochs/SeaBIOS strings\n");
		return 1;
	}

	printf("ok dmi_warp default sys_vendor=%s product_name=%s bios_vendor=%s table_bytes=%zd\n",
	       sys_vendor, product_name, bios_vendor, dmi_len);
	return 0;
}

static int check_profile(const struct expected_profile *p)
{
	uint8_t ep[64], dmi[8192], raw[1024];
	char modalias[1024];
	ssize_t ep_len, dmi_len;
	uint8_t sum = 0;
	size_t off = 0, i;
	struct {
		uint8_t type;
		uint8_t fmt_len;
		uint16_t handle;
		size_t start;
		size_t total_len;
	} entries[5];
	const char *expected_dirs[5] = { "0-0", "1-0", "2-0", "3-0", "127-0" };
	int seen_dirs[5] = { 0, 0, 0, 0, 0 };
	const char *leak;
	struct stat st;
	DIR *dir;
	struct dirent *de;

	if (check_id_field("bios_vendor", p->bios_vendor) ||
	    check_id_field("bios_version", p->bios_version) ||
	    check_id_field("bios_date", p->bios_date) ||
	    check_id_field("bios_release", p->bios_release) ||
	    check_id_field("sys_vendor", p->sys_vendor) ||
	    check_id_field("product_name", p->product_name) ||
	    check_id_field("product_version", p->product_version) ||
	    check_id_field("product_serial", p->product_serial) ||
	    check_id_field("product_uuid", p->product_uuid_str) ||
	    check_id_field("product_sku", p->product_sku) ||
	    check_id_field("product_family", p->product_family) ||
	    check_id_field("board_vendor", p->board_vendor) ||
	    check_id_field("board_name", p->board_name) ||
	    check_id_field("board_version", p->board_version) ||
	    check_id_field("board_serial", p->board_serial) ||
	    check_id_field("board_asset_tag", p->board_asset_tag) ||
	    check_id_field("chassis_vendor", p->chassis_vendor) ||
	    check_id_field("chassis_type", p->chassis_type_str) ||
	    check_id_field("chassis_version", p->chassis_version) ||
	    check_id_field("chassis_serial", p->chassis_serial) ||
	    check_id_field("chassis_asset_tag", p->chassis_asset_tag))
		return 1;

	if (stat("/sys/class/dmi/id/ec_firmware_release", &st) == 0) {
		fprintf(stderr,
			"reason: unexpected ec_firmware_release present\n");
		return 1;
	}

	if (read_sysfs_line("/sys/class/dmi/id/modalias", modalias,
			    sizeof(modalias)) != 0) {
		fprintf(stderr, "reason: missing modalias\n");
		return 1;
	}
	leak = find_forbidden_ci((const uint8_t *)modalias, strlen(modalias));
	if (leak) {
		fprintf(stderr, "reason: modalias leaked '%s': %s\n",
			leak, modalias);
		return 1;
	}

	ep_len = read_file_all("/sys/firmware/dmi/tables/smbios_entry_point",
			       ep, sizeof(ep));
	if (ep_len != 24) {
		fprintf(stderr, "reason: smbios_entry_point len=%zd expected 24\n",
			ep_len);
		return 1;
	}
	if (memcmp(ep, "_SM3_", 5) != 0 || ep[6] != 24 || ep[7] != 3 ||
	    ep[8] != 0 || ep[9] != 0 || ep[10] != 1) {
		fprintf(stderr, "reason: invalid SMBIOS 3.0 entry point header\n");
		return 1;
	}
	for (i = 0; i < 24; i++)
		sum = (uint8_t)(sum + ep[i]);
	if (sum != 0) {
		fprintf(stderr,
			"reason: invalid SMBIOS 3.0 entry point checksum (sum=%u)\n",
			sum);
		return 1;
	}
	if (get_le64(ep + 16) != 0) {
		fprintf(stderr,
			"reason: smbios_entry_point leaked non-zero phys addr\n");
		return 1;
	}

	dmi_len = read_file_all("/sys/firmware/dmi/tables/DMI", dmi, sizeof(dmi));
	if (dmi_len <= 0 || (uint32_t)dmi_len != get_le32(ep + 12)) {
		fprintf(stderr,
			"reason: DMI table size %zd != entry point size %u\n",
			dmi_len, get_le32(ep + 12));
		return 1;
	}

	leak = find_forbidden_ci(dmi, (size_t)dmi_len);
	if (leak) {
		fprintf(stderr, "reason: raw DMI table leaked '%s'\n", leak);
		return 1;
	}

	/* Walk exact 5-structure synthetic SMBIOS table: Types 0, 1, 2, 3, 127. */
	for (i = 0; i < 5; i++) {
		const uint8_t *e;
		size_t pos;

		if (off + 4 > (size_t)dmi_len) {
			fprintf(stderr,
				"reason: truncated SMBIOS table at entry %zu\n", i);
			return 1;
		}
		e = dmi + off;
		if (e[1] < 4 || off + e[1] + 2 > (size_t)dmi_len) {
			fprintf(stderr,
				"reason: bad SMBIOS entry %zu length %u\n",
				i, e[1]);
			return 1;
		}
		pos = off + e[1];
		while (pos + 1 < (size_t)dmi_len && (dmi[pos] || dmi[pos + 1]))
			pos++;
		if (pos + 1 >= (size_t)dmi_len || dmi[pos] || dmi[pos + 1]) {
			fprintf(stderr,
				"reason: unterminated string set at entry %zu\n", i);
			return 1;
		}
		entries[i].type = e[0];
		entries[i].fmt_len = e[1];
		entries[i].handle = get_le16(e + 2);
		entries[i].start = off;
		entries[i].total_len = (pos + 2) - off;
		off = pos + 2;
	}

	if (off != (size_t)dmi_len) {
		fprintf(stderr,
			"reason: trailing bytes in DMI table (%zu != %zd)\n",
			off, dmi_len);
		return 1;
	}

	if (entries[0].type != 0 || entries[0].fmt_len != 24 ||
	    entries[0].handle != 0x0000 ||
	    entries[1].type != 1 || entries[1].fmt_len != 27 ||
	    entries[1].handle != 0x0001 ||
	    entries[2].type != 2 || entries[2].fmt_len != 15 ||
	    entries[2].handle != 0x0002 ||
	    entries[3].type != 3 || entries[3].fmt_len != 21 ||
	    entries[3].handle != 0x0003 ||
	    entries[4].type != 127 || entries[4].fmt_len != 4 ||
	    entries[4].handle != 0x007F) {
		fprintf(stderr, "reason: unexpected SMBIOS entry layout\n");
		return 1;
	}

	/* Verify decoded raw table strings and binary UUID match profile. */
	{
		const uint8_t *t0 = dmi + entries[0].start;
		const uint8_t *t1 = dmi + entries[1].start;
		const uint8_t *t2 = dmi + entries[2].start;
		const uint8_t *t3 = dmi + entries[3].start;

		if (check_raw_str("type0.bios_vendor", t0, entries[0].total_len,
				  t0[1], t0[4], p->bios_vendor) ||
		    check_raw_str("type0.bios_version", t0, entries[0].total_len,
				  t0[1], t0[5], p->bios_version) ||
		    check_raw_str("type0.bios_date", t0, entries[0].total_len,
				  t0[1], t0[8], p->bios_date) ||
		    check_raw_str("type1.sys_vendor", t1, entries[1].total_len,
				  t1[1], t1[4], p->sys_vendor) ||
		    check_raw_str("type1.product_name", t1, entries[1].total_len,
				  t1[1], t1[5], p->product_name) ||
		    check_raw_str("type1.product_version", t1, entries[1].total_len,
				  t1[1], t1[6], p->product_version) ||
		    check_raw_str("type1.product_serial", t1, entries[1].total_len,
				  t1[1], t1[7], p->product_serial))
			return 1;
		if (memcmp(t1 + 8, p->product_uuid, 16) != 0) {
			fprintf(stderr, "reason: raw Type 1 UUID mismatch\n");
			return 1;
		}
		if (check_raw_str("type1.product_sku", t1, entries[1].total_len,
				  t1[1], t1[25], p->product_sku) ||
		    check_raw_str("type1.product_family", t1, entries[1].total_len,
				  t1[1], t1[26], p->product_family) ||
		    check_raw_str("type2.board_vendor", t2, entries[2].total_len,
				  t2[1], t2[4], p->board_vendor) ||
		    check_raw_str("type2.board_name", t2, entries[2].total_len,
				  t2[1], t2[5], p->board_name) ||
		    check_raw_str("type2.board_version", t2, entries[2].total_len,
				  t2[1], t2[6], p->board_version) ||
		    check_raw_str("type2.board_serial", t2, entries[2].total_len,
				  t2[1], t2[7], p->board_serial) ||
		    check_raw_str("type2.board_asset_tag", t2, entries[2].total_len,
				  t2[1], t2[8], p->board_asset_tag) ||
		    check_raw_str("type3.chassis_vendor", t3, entries[3].total_len,
				  t3[1], t3[4], p->chassis_vendor))
			return 1;
		if ((t3[5] & 0x7F) != p->chassis_type) {
			fprintf(stderr,
				"reason: raw type3.chassis_type=%u expected %u\n",
				t3[5] & 0x7F, p->chassis_type);
			return 1;
		}
		if (check_raw_str("type3.chassis_version", t3, entries[3].total_len,
				  t3[1], t3[6], p->chassis_version) ||
		    check_raw_str("type3.chassis_serial", t3, entries[3].total_len,
				  t3[1], t3[7], p->chassis_serial) ||
		    check_raw_str("type3.chassis_asset_tag", t3, entries[3].total_len,
				  t3[1], t3[8], p->chassis_asset_tag))
			return 1;
	}

	/* Verify dmi-sysfs (dmi_walk()) exposes exact synthetic entries only. */
	dir = opendir("/sys/firmware/dmi/entries");
	if (!dir) {
		fprintf(stderr, "reason: /sys/firmware/dmi/entries missing\n");
		return 1;
	}
	while ((de = readdir(dir)) != NULL) {
		int matched = 0;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		for (i = 0; i < 5; i++) {
			if (strcmp(de->d_name, expected_dirs[i]) == 0) {
				seen_dirs[i] = 1;
				matched = 1;
				break;
			}
		}
		if (!matched) {
			fprintf(stderr,
				"reason: unexpected dmi-sysfs entry '%s'\n",
				de->d_name);
			closedir(dir);
			return 1;
		}
	}
	closedir(dir);

	for (i = 0; i < 5; i++) {
		char path[128];
		ssize_t rlen;

		if (!seen_dirs[i]) {
			fprintf(stderr, "reason: missing dmi-sysfs entry %s\n",
				expected_dirs[i]);
			return 1;
		}
		snprintf(path, sizeof(path), "/sys/firmware/dmi/entries/%s/raw",
			 expected_dirs[i]);
		rlen = read_file_all(path, raw, sizeof(raw));
		if (rlen != (ssize_t)entries[i].total_len ||
		    memcmp(raw, dmi + entries[i].start,
			   entries[i].total_len) != 0) {
			fprintf(stderr,
				"reason: dmi-sysfs %s/raw mismatch (len=%zd expected %zu)\n",
				expected_dirs[i], rlen, entries[i].total_len);
			return 1;
		}
	}

	printf("ok dmi_warp profile=%s sys_vendor=%s product_name=%s uuid=%s table_bytes=%zd entries=5 checksum=ok leaks=0\n",
	       p->name, p->sys_vendor, p->product_name, p->product_uuid_str,
	       dmi_len);
	return 0;
}

int main(int argc, char **argv)
{
	size_t i;

	if (argc == 2 && strcmp(argv[1], "default") == 0)
		return check_default();
	if (argc == 3 && strcmp(argv[1], "profile") == 0) {
		for (i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++) {
			if (strcmp(argv[2], profiles[i].name) == 0)
				return check_profile(&profiles[i]);
		}
		fprintf(stderr, "reason: unknown profile '%s'\n", argv[2]);
		return 2;
	}
	fprintf(stderr, "usage: dmi-warp-test default | profile <generic|pc>\n");
	return 2;
}
