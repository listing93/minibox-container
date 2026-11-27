/*
 * imgprobe.c - 測試用的小程式：不經過網路，直接測試映像檔用到的零件。
 * 給 tests/test_oci.sh 用。
 *
 *   imgprobe sha256 <檔案>           印出 SHA-256
 *   imgprobe untar <目錄> root|rootless
 *                                    從 stdin 讀 tar，解開到目錄裡，
 *                                    印出整個串流的 SHA-256
 *   imgprobe json [key 或索引]...     從 stdin 讀 JSON，依序往下找，
 *                                    印出找到的字串或數字
 */
#include "json.h"
#include "sha256.h"
#include "tar.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int cmd_untar(const char *dir, const char *mode)
{
	char hex[SHA256_HEX_LEN + 1];
	struct sha256 ctx;
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	if (fd < 0) {
		perror(dir);
		return 1;
	}
	sha256_init(&ctx);
	if (tar_extract(STDIN_FILENO, fd, strcmp(mode, "rootless") == 0,
			&ctx) < 0)
		return 1;
	sha256_final_hex(&ctx, hex);
	printf("%s\n", hex);
	return 0;
}

static int cmd_json(int argc, char **argv)
{
	static char buf[1 << 20];
	size_t len = fread(buf, 1, sizeof(buf), stdin);
	struct json j;
	char out[4096];
	int tok = 0, i;

	if (json_parse(&j, buf, len) < 0)
		return 1;
	for (i = 0; i < argc && tok >= 0; i++) {
		if (j.tok[tok].type == JSON_ARRAY)
			tok = json_at(&j, tok, atoi(argv[i]));
		else
			tok = json_get(&j, tok, argv[i]);
	}
	if (tok < 0) {
		puts("(missing)");
	} else if (j.tok[tok].type == JSON_STRING) {
		if (json_string(&j, tok, out, sizeof(out)) < 0)
			puts("(bad string)");
		else
			puts(out);
	} else {
		printf("%.*s\n", (int)(j.tok[tok].end - j.tok[tok].start),
		       buf + j.tok[tok].start);
	}
	json_free(&j);
	return 0;
}

int main(int argc, char **argv)
{
	char hex[SHA256_HEX_LEN + 1];

	if (argc == 3 && strcmp(argv[1], "sha256") == 0) {
		if (sha256_file(argv[2], hex) < 0) {
			perror(argv[2]);
			return 1;
		}
		printf("%s\n", hex);
		return 0;
	}
	if (argc == 4 && strcmp(argv[1], "untar") == 0)
		return cmd_untar(argv[2], argv[3]);
	if (argc >= 2 && strcmp(argv[1], "json") == 0)
		return cmd_json(argc - 2, argv + 2);

	fprintf(stderr, "usage: imgprobe sha256 FILE | untar DIR root|rootless"
			" | json [KEY]...\n");
	return 2;
}
