/*
 * image.c - 本機的映像檔倉庫：下載（pull）、讀取、列出、刪除。
 *
 * 一個 OCI 映像檔由三種東西組成，全部用內容的 SHA-256 當名字：
 *
 *   index      （多平台的映像檔才有）每個平台各一份 manifest 的清單
 *   manifest   這個平台的映像檔由哪個設定檔、哪幾個 layer 組成
 *   config     預設的指令、環境變數、工作目錄，以及每個 layer 解壓後的
 *              digest（diff_id）
 *   layer      一個 tar.gz，內容是相對於下一層的變化
 *
 * 本機的存放方式：
 *
 *   <state>/images/
 *   ├── lock                   flock：pull、rmi、run 互相協調
 *   ├── repositories           每行一個「名稱 manifest 的 digest」
 *   ├── blobs/sha256/<hex>     manifest 和設定檔的原始內容
 *   ├── layers/<diff_id>/      解開的 layer，不同映像檔共用同一份
 *   └── tmp/                   下載和解壓中的暫存檔
 *
 * 容器啟動時，映像檔的 layer 由下往上當成 overlayfs 的 lowerdir（見
 * overlay.c），所以映像檔本身永遠不會被修改，很多容器可以同時共用。
 */
#include "image.h"
#include "json.h"
#include "sha256.h"
#include "state.h"
#include "tar.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__)
#define IMAGE_ARCH "amd64"
#elif defined(__aarch64__)
#define IMAGE_ARCH "arm64"
#else
#error "minibox images support x86_64 and aarch64 only"
#endif

#define BLOB_MAX (4 * 1024 * 1024) /* manifest、設定檔的大小上限 */

/* 一行 repositories 檔案 */
struct repo_entry {
	char name[IMAGE_NAME_MAX];
	char digest[DIGEST_LEN + 1];
};

/* ------------------------------------------------------------------------ */
/* 路徑                                                                      */
/* ------------------------------------------------------------------------ */

static int images_dir(bool rootless, char *out)
{
	char base[PATH_MAX];

	if (state_dir(rootless, base) < 0)
		return -1;
	if (snprintf(out, PATH_MAX, "%s/images", base) >= PATH_MAX) {
		log_error("state directory path too long");
		return -1;
	}
	return 0;
}

/* <images>/<sub>/<name>，name 可以是 NULL */
static int image_path(bool rootless, const char *sub, const char *name,
		      char *out)
{
	char dir[PATH_MAX];
	int n;

	if (images_dir(rootless, dir) < 0)
		return -1;
	if (name)
		n = snprintf(out, PATH_MAX, "%s/%s/%s", dir, sub, name);
	else
		n = snprintf(out, PATH_MAX, "%s/%s", dir, sub);
	if (n < 0 || n >= PATH_MAX) {
		log_error("image path too long");
		return -1;
	}
	return 0;
}

/* blobs/sha256/<hex> */
static int blob_path(bool rootless, const char *digest, char *out)
{
	return image_path(rootless, "blobs/sha256", digest + 7, out);
}

/* layers/<diff_id 的 hex> */
static int layer_path(bool rootless, const char *diff_id, char *out)
{
	return image_path(rootless, "layers", diff_id + 7, out);
}

int image_lock(bool rootless, int op)
{
	char dir[PATH_MAX], path[PATH_MAX];
	int fd;

	if (images_dir(rootless, dir) < 0 || mkdir_p(dir, 0700) < 0 ||
	    image_path(rootless, "lock", NULL, path) < 0) {
		log_errno("create the image directory");
		return -1;
	}
	fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		log_errno("open %s", path);
		return -1;
	}
	while (flock(fd, op) < 0) {
		if (errno != EINTR) {
			log_errno("lock %s", path);
			close(fd);
			return -1;
		}
	}
	return fd;
}

/* ------------------------------------------------------------------------ */
/* repositories：名稱 → manifest                                             */
/* ------------------------------------------------------------------------ */

static int read_repos(bool rootless, struct repo_entry **list, size_t *count)
{
	char path[PATH_MAX], line[IMAGE_NAME_MAX + DIGEST_LEN + 8];
	struct repo_entry *grown, e;
	size_t cap = 0;
	FILE *f;

	*list = NULL;
	*count = 0;
	if (image_path(rootless, "repositories", NULL, path) < 0)
		return -1;
	f = fopen(path, "re");
	if (!f) {
		if (errno == ENOENT)
			return 0;
		log_errno("open %s", path);
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%1023s %71s", e.name, e.digest) != 2 ||
		    !digest_valid(e.digest))
			continue;
		if (*count == cap) {
			cap = cap ? cap * 2 : 16;
			grown = realloc(*list, cap * sizeof(**list));
			if (!grown) {
				log_errno("realloc");
				fclose(f);
				free(*list);
				*list = NULL;
				return -1;
			}
			*list = grown;
		}
		(*list)[(*count)++] = e;
	}
	fclose(f);
	return 0;
}

/* 先寫到暫存檔再 rename()，讀的一方不會看到寫一半的檔案 */
static int write_repos(bool rootless, const struct repo_entry *list,
		       size_t count)
{
	char path[PATH_MAX], tmp[PATH_MAX + 4];
	size_t i;
	FILE *f;
	int err;

	if (image_path(rootless, "repositories", NULL, path) < 0)
		return -1;
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "we");
	if (!f) {
		log_errno("create %s", tmp);
		return -1;
	}
	for (i = 0; i < count; i++)
		fprintf(f, "%s %s\n", list[i].name, list[i].digest);
	err = ferror(f);
	if (fclose(f) != 0 || err || rename(tmp, path) < 0) {
		log_errno("write %s", path);
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int set_repo(bool rootless, const char *name, const char *digest)
{
	struct repo_entry *list, *grown;
	size_t count, i;
	int ret;

	if (read_repos(rootless, &list, &count) < 0)
		return -1;
	for (i = 0; i < count; i++)
		if (strcmp(list[i].name, name) == 0)
			break;
	if (i == count) {
		grown = realloc(list, (count + 1) * sizeof(*list));
		if (!grown) {
			log_errno("realloc");
			free(list);
			return -1;
		}
		list = grown;
		count++;
		snprintf(list[i].name, sizeof(list[i].name), "%s", name);
	}
	snprintf(list[i].digest, sizeof(list[i].digest), "%s", digest);
	ret = write_repos(rootless, list, count);
	free(list);
	return ret;
}

/* ------------------------------------------------------------------------ */
/* 讀取 manifest 和設定檔                                                    */
/* ------------------------------------------------------------------------ */

/* 讀出整個檔案（最多 BLOB_MAX），結果要 free */
static char *slurp(const char *path, size_t *len)
{
	struct stat st;
	char *buf;
	int n;

	if (stat(path, &st) < 0)
		return NULL;
	if (st.st_size > BLOB_MAX) {
		errno = EFBIG;
		return NULL;
	}
	buf = malloc((size_t)st.st_size + 1);
	if (!buf)
		return NULL;
	n = read_file(path, buf, (size_t)st.st_size + 1);
	if (n < 0) {
		free(buf);
		return NULL;
	}
	*len = (size_t)n;
	return buf;
}

static void free_strings(char **arr)
{
	if (!arr)
		return;
	for (char **p = arr; *p; p++)
		free(*p);
	free(arr);
}

/*
 * JSON 的字串陣列 → 以 NULL 結尾的 char *[]。
 * tok 不存在或是 null 時回傳 NULL 且 *ok 為 true。
 */
static char **string_array(const struct json *j, int tok, bool *ok)
{
	char **arr;
	int n, i;

	*ok = true;
	if (tok < 0 || j->tok[tok].type == JSON_NULL)
		return NULL;
	n = json_len(j, tok);
	if (n < 0 || j->tok[tok].type != JSON_ARRAY)
		goto bad;
	arr = calloc((size_t)n + 1, sizeof(*arr));
	if (!arr)
		goto bad;
	for (i = 0; i < n; i++) {
		arr[i] = json_strdup(j, json_at(j, tok, i));
		if (!arr[i]) {
			free_strings(arr);
			goto bad;
		}
	}
	return arr;
bad:
	*ok = false;
	return NULL;
}

/* "2024-07-22T22:26:43.123456789Z" → Unix 時間；看不懂就回傳 0 */
static long long parse_time(const char *s)
{
	struct tm tm;

	memset(&tm, 0, sizeof(tm));
	if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon,
			 &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
			 &tm.tm_sec) != 6)
		return 0;
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	return (long long)timegm(&tm);
}

/* 讀設定檔：預設指令、環境變數等等，以及每個 layer 的 diff_id */
static int load_config(bool rootless, struct image *img, char ***diff_ids)
{
	char path[PATH_MAX], *body, *created;
	struct json j;
	int cfg, rootfs, ret = -1;
	bool ok1, ok2, ok3, ok4;
	size_t len;

	if (blob_path(rootless, img->config, path) < 0)
		return -1;
	body = slurp(path, &len);
	if (!body) {
		log_errno("read the image config %s", path);
		return -1;
	}
	if (json_parse(&j, body, len) < 0)
		goto out;

	cfg = json_get(&j, 0, "config");
	img->env = string_array(&j, json_get(&j, cfg, "Env"), &ok1);
	img->entrypoint = string_array(&j, json_get(&j, cfg, "Entrypoint"),
				       &ok2);
	img->cmd = string_array(&j, json_get(&j, cfg, "Cmd"), &ok3);
	rootfs = json_get(&j, 0, "rootfs");
	*diff_ids = string_array(&j, json_get(&j, rootfs, "diff_ids"), &ok4);
	img->workdir = json_strdup(&j, json_get(&j, cfg, "WorkingDir"));
	img->user = json_strdup(&j, json_get(&j, cfg, "User"));
	created = json_strdup(&j, json_get(&j, 0, "created"));
	img->created = parse_time(created);
	free(created);
	json_free(&j);

	if (!ok1 || !ok2 || !ok3 || !ok4 || !*diff_ids) {
		log_error("invalid image config %s", img->config);
		goto out;
	}
	/* 空字串等於沒有指定 */
	if (img->workdir && !img->workdir[0]) {
		free(img->workdir);
		img->workdir = NULL;
	}
	if (img->user && !img->user[0]) {
		free(img->user);
		img->user = NULL;
	}
	ret = 0;
out:
	free(body);
	return ret;
}

/* 讀本機的 manifest：設定檔的 digest，以及所有 layer 加起來的大小 */
static int read_manifest(bool rootless, const char *manifest, char *config,
			 long long *total)
{
	char path[PATH_MAX], *body;
	long long size;
	struct json j;
	size_t len;
	int layers, i, n, ret = -1;

	if (!digest_valid(manifest) || blob_path(rootless, manifest, path) < 0)
		return -1;
	body = slurp(path, &len);
	if (!body) {
		if (errno != ENOENT)
			log_errno("read the image manifest %s", path);
		return -1;
	}
	if (json_parse(&j, body, len) < 0)
		goto out;
	if (json_string(&j, json_get(&j, json_get(&j, 0, "config"), "digest"),
			config, DIGEST_LEN + 1) < 0 || !digest_valid(config)) {
		log_error("invalid image manifest %s", manifest);
	} else {
		*total = 0;
		layers = json_get(&j, 0, "layers");
		n = json_len(&j, layers);
		for (i = 0; i < n; i++)
			if (json_int(&j, json_get(&j, json_at(&j, layers, i),
						  "size"), &size))
				*total += size;
		ret = 0;
	}
	json_free(&j);
out:
	free(body);
	return ret;
}

int image_load_digest(bool rootless, const char *manifest, struct image *img)
{
	char path[PATH_MAX], **diff_ids = NULL;
	struct stat st;
	int i, n, ret = -1;

	memset(img, 0, sizeof(*img));
	snprintf(img->manifest, sizeof(img->manifest), "%s", manifest);
	if (read_manifest(rootless, manifest, img->config, &img->size) < 0 ||
	    load_config(rootless, img, &diff_ids) < 0)
		goto out;
	for (n = 0; diff_ids[n]; n++)
		;
	img->layers = calloc((size_t)n + 1, sizeof(char *));
	if (!img->layers) {
		log_errno("calloc");
		goto out;
	}
	for (i = 0; i < n; i++) {
		if (!digest_valid(diff_ids[i]) ||
		    layer_path(rootless, diff_ids[i], path) < 0 ||
		    !(img->layers[i] = strdup(path)))
			goto out;
		if (stat(path, &st) < 0) {
			log_error("layer %.19s of the image is missing; pull "
				  "the image again", diff_ids[i]);
			goto out;
		}
		img->nlayers++;
	}
	if (img->nlayers == 0) {
		log_error("the image has no layers");
		goto out;
	}
	ret = 0;
out:
	free_strings(diff_ids);
	if (ret < 0)
		image_free(img);
	return ret;
}

int image_load(bool rootless, const char *name, struct image *img)
{
	struct image_ref ref;
	struct repo_entry *list;
	char full[IMAGE_NAME_MAX];
	size_t count, i;
	int ret;

	memset(img, 0, sizeof(*img));
	if (ref_parse(name, &ref) < 0)
		return -1;
	ref_format(&ref, full, sizeof(full));
	if (read_repos(rootless, &list, &count) < 0)
		return -1;
	for (i = 0; i < count; i++)
		if (strcmp(list[i].name, full) == 0)
			break;
	if (i == count) {
		free(list);
		errno = ENOENT;
		return -1;
	}
	ret = image_load_digest(rootless, list[i].digest, img);
	free(list);
	if (ret == 0)
		snprintf(img->name, sizeof(img->name), "%s", full);
	return ret;
}

void image_free(struct image *img)
{
	if (img->layers) {
		for (int i = 0; img->layers[i]; i++)
			free(img->layers[i]);
		free(img->layers);
	}
	free_strings(img->env);
	free_strings(img->entrypoint);
	free_strings(img->cmd);
	free(img->workdir);
	free(img->user);
	memset(img, 0, sizeof(*img));
}

int image_list(bool rootless, struct image **list, size_t *count)
{
	struct repo_entry *repos;
	size_t nrepos, i;

	*count = 0;
	if (read_repos(rootless, &repos, &nrepos) < 0)
		return -1;
	*list = calloc(nrepos ? nrepos : 1, sizeof(**list));
	if (!*list) {
		free(repos);
		return -1;
	}
	for (i = 0; i < nrepos; i++) {
		if (image_load_digest(rootless, repos[i].digest,
				      &(*list)[*count]) < 0)
			continue;
		snprintf((*list)[*count].name, sizeof((*list)[*count].name),
			 "%s", repos[i].name);
		(*count)++;
	}
	free(repos);
	return 0;
}

void image_free_list(struct image *list, size_t count)
{
	for (size_t i = 0; i < count; i++)
		image_free(&list[i]);
	free(list);
}

/* ------------------------------------------------------------------------ */
/* pull                                                                     */
/* ------------------------------------------------------------------------ */

/* 一個 pull 需要的東西 */
struct puller {
	FILE *out; /* 進度訊息印到哪裡 */
	bool rootless;
	struct image_ref ref;
	struct registry reg;
	char tmpdir[PATH_MAX];
};

/* 把一段內容存成 blob（內容定址：名字就是它的 digest） */
static int store_blob(struct puller *p, const char *digest, const char *data,
		      size_t len)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	int fd;

	if (blob_path(p->rootless, digest, path) < 0 ||
	    snprintf(tmp, sizeof(tmp), "%s/blob", p->tmpdir) >= PATH_MAX)
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
		  0644);
	if (fd < 0 || write(fd, data, len) != (ssize_t)len || close(fd) < 0 ||
	    rename(tmp, path) < 0) {
		log_errno("store %s", path);
		if (fd >= 0)
			close(fd);
		unlink(tmp);
		return -1;
	}
	return 0;
}

static bool media_type_is(const char *type, const char *a, const char *b)
{
	return strcmp(type, a) == 0 || strcmp(type, b) == 0;
}

/* 下載 manifest，確認它的 SHA-256 和 expect 一樣（expect 不是空字串時） */
static int fetch_manifest(struct puller *p, const char *reference,
			  const char *expect, char **body, size_t *len,
			  struct json *j, char *type, char *digest)
{
	char hex[SHA256_HEX_LEN + 1], field[128];

	if (registry_get_manifest(&p->reg, reference, body, len, type,
				  128) < 0)
		return -1;
	sha256_hex(*body, *len, hex);
	snprintf(digest, DIGEST_LEN + 1, "sha256:%s", hex);
	if (expect[0] && strcmp(digest, expect) != 0) {
		log_error("manifest does not match its digest %s (got %s)",
			  expect, digest);
		goto fail;
	}
	if (json_parse(j, *body, *len) < 0)
		goto fail;
	/* mediaType 欄位比 Content-Type 可靠（有些 registry 不會設定） */
	if (json_string(j, json_get(j, 0, "mediaType"), field,
			sizeof(field)) == 0)
		snprintf(type, 128, "%s", field);
	return 0;
fail:
	free(*body);
	*body = NULL;
	return -1;
}

/* 從多平台的 index 裡選出 linux/<這台機器的架構> 的 manifest */
static int pick_platform(const struct json *j, char *digest)
{
	char os[32], arch[32], variant[32];
	int list = json_get(j, 0, "manifests"), n = json_len(j, list), i, m, pl;

	for (i = 0; i < n; i++) {
		m = json_at(j, list, i);
		pl = json_get(j, m, "platform");
		if (json_string(j, json_get(j, pl, "os"), os, sizeof(os)) < 0 ||
		    json_string(j, json_get(j, pl, "architecture"), arch,
				sizeof(arch)) < 0)
			continue;
		if (json_string(j, json_get(j, pl, "variant"), variant,
				sizeof(variant)) < 0)
			variant[0] = '\0';
		if (strcmp(os, "linux") != 0 || strcmp(arch, IMAGE_ARCH) != 0)
			continue;
		if (strcmp(IMAGE_ARCH, "arm64") == 0 && variant[0] &&
		    strcmp(variant, "v8") != 0)
			continue;
		if (json_string(j, json_get(j, m, "digest"), digest,
				DIGEST_LEN + 1) == 0 && digest_valid(digest))
			return 0;
	}
	log_error("the image has no version for linux/%s", IMAGE_ARCH);
	return -1;
}

/*
 * 解開一個 layer 的 blob。gzip 交給 gzip 指令解壓，解壓後的串流一邊解開、
 * 一邊算 SHA-256，最後和設定檔裡的 diff_id 比對。
 * 先解到暫存目錄，成功之後才 rename() 成正式的名字，所以 layers/ 底下
 * 不會出現解到一半的 layer。
 */
static int extract_layer(struct puller *p, const char *blob, bool gzipped,
			 const char *diff_id, const char *dest)
{
	char tmp[PATH_MAX], hex[SHA256_HEX_LEN + 1];
	int in = -1, stream = -1, dirfd = -1, pipefd[2], status, ret = -1;
	struct sha256 ctx;
	pid_t pid = -1;

	if (snprintf(tmp, sizeof(tmp), "%s/layer-XXXXXX", p->tmpdir) >=
	    PATH_MAX || !mkdtemp(tmp)) {
		log_errno("create a temporary directory in %s", p->tmpdir);
		return -1;
	}
	in = open(blob, O_RDONLY | O_CLOEXEC);
	dirfd = open(tmp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (in < 0 || dirfd < 0) {
		log_errno("open %s", in < 0 ? blob : tmp);
		goto out;
	}

	if (!gzipped) {
		stream = in;
		in = -1;
	} else {
		if (pipe2(pipefd, O_CLOEXEC) < 0) {
			log_errno("pipe2");
			goto out;
		}
		pid = fork();
		if (pid < 0) {
			log_errno("fork");
			close(pipefd[0]);
			close(pipefd[1]);
			goto out;
		}
		if (pid == 0) {
			dup2(in, STDIN_FILENO);
			dup2(pipefd[1], STDOUT_FILENO);
			execlp("gzip", "gzip", "-dc", (char *)NULL);
			_exit(127);
		}
		close(pipefd[1]);
		stream = pipefd[0];
	}

	sha256_init(&ctx);
	ret = tar_extract(stream, dirfd, p->rootless, &ctx);
	close(stream); /* tar 提早失敗時，gzip 會收到 SIGPIPE 結束 */
	stream = -1;
	if (pid > 0) {
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		if (ret == 0 && (!WIFEXITED(status) || WEXITSTATUS(status))) {
			log_error("could not decompress the layer (gzip exit "
				  "status %d)", WIFEXITED(status) ?
				  WEXITSTATUS(status) : -1);
			ret = -1;
		}
	}
	if (ret < 0)
		goto out;

	sha256_final_hex(&ctx, hex);
	if (strcmp(hex, diff_id + 7) != 0) {
		log_error("layer content does not match its diff_id %s",
			  diff_id);
		ret = -1;
		goto out;
	}
	/* mkdtemp 建的是 0700；layer 的根目錄要讓 overlayfs 正常讀取 */
	if (fchmod(dirfd, 0755) < 0 || rename(tmp, dest) < 0) {
		/* 另一個 minibox 剛好先解好同一個 layer 也算成功 */
		if (errno != EEXIST && errno != ENOTEMPTY) {
			log_errno("store layer %s", dest);
			ret = -1;
		}
	}
out:
	if (in >= 0)
		close(in);
	if (stream >= 0)
		close(stream);
	if (dirfd >= 0)
		close(dirfd);
	remove_tree(tmp); /* rename 成功時已經不存在了 */
	return ret;
}

static void format_size(long long bytes, char *out, size_t size)
{
	if (bytes >= 1024 * 1024)
		snprintf(out, size, "%.1f MB", (double)bytes / (1024 * 1024));
	else
		snprintf(out, size, "%.1f kB", (double)bytes / 1024);
}

/* 下載並解開一個 layer（本機已經有就跳過） */
static int pull_layer(struct puller *p, const struct json *j, int desc,
		      const char *diff_id)
{
	char digest[DIGEST_LEN + 1], type[128], dest[PATH_MAX], blob[PATH_MAX],
		size_str[32];
	long long size;
	struct stat st;
	bool gzipped;
	int ret;

	if (json_string(j, json_get(j, desc, "digest"), digest,
			sizeof(digest)) < 0 || !digest_valid(digest) ||
	    json_string(j, json_get(j, desc, "mediaType"), type,
			sizeof(type)) < 0 ||
	    !json_int(j, json_get(j, desc, "size"), &size)) {
		log_error("invalid layer in the manifest");
		return -1;
	}
	if (!digest_valid(diff_id) || layer_path(p->rootless, diff_id, dest) < 0)
		return -1;
	if (stat(dest, &st) == 0) {
		fprintf(p->out, "  %.12s: already exists\n", digest + 7);
		return 0;
	}

	if (media_type_is(type, "application/vnd.oci.image.layer.v1.tar+gzip",
			  "application/vnd.docker.image.rootfs.diff.tar.gzip"))
		gzipped = true;
	else if (media_type_is(type, "application/vnd.oci.image.layer.v1.tar",
			       "application/vnd.docker.image.rootfs.diff.tar"))
		gzipped = false;
	else {
		log_error("unsupported layer type %s (only gzip or uncompressed "
			  "tar layers are supported)", type);
		return -1;
	}

	format_size(size, size_str, sizeof(size_str));
	fprintf(p->out, "  %.12s: downloading %s\n", digest + 7, size_str);
	fflush(p->out);
	if (snprintf(blob, sizeof(blob), "%s/%.12s", p->tmpdir, digest + 7) >=
	    PATH_MAX || registry_get_blob(&p->reg, digest, size, blob) < 0)
		return -1;
	ret = extract_layer(p, blob, gzipped, diff_id, dest);
	unlink(blob); /* 解開之後就不需要壓縮檔了 */
	if (ret == 0)
		fprintf(p->out, "  %.12s: done\n", digest + 7);
	return ret;
}

/* 下載設定檔（本機已經有就跳過）。內容定址，所以已經有的一定是對的。 */
static int pull_config(struct puller *p, const char *digest, long long size)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	struct stat st;

	if (blob_path(p->rootless, digest, path) < 0)
		return -1;
	if (stat(path, &st) == 0)
		return 0;
	if (snprintf(tmp, sizeof(tmp), "%s/config", p->tmpdir) >= PATH_MAX ||
	    registry_get_blob(&p->reg, digest, size, tmp) < 0)
		return -1;
	if (rename(tmp, path) < 0) {
		log_errno("store %s", path);
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int pull(struct puller *p, const char *name)
{
	char type[128], digest[DIGEST_LEN + 1], child[DIGEST_LEN + 1],
		config[DIGEST_LEN + 1], **diff_ids = NULL;
	char *body = NULL;
	struct image img;
	struct json j = { 0 };
	long long config_size;
	bool ok;
	size_t len;
	int layers, n, i, ret = -1;

	fprintf(p->out, "Pulling %s (linux/%s)\n", name, IMAGE_ARCH);
	fflush(p->out);
	if (fetch_manifest(p, p->ref.digest[0] ? p->ref.digest : p->ref.tag,
			   p->ref.digest, &body, &len, &j, type, digest) < 0)
		return -1;

	/* 多平台的映像檔：先選平台，再下載那個平台的 manifest */
	if (media_type_is(type, "application/vnd.oci.image.index.v1+json",
			  "application/vnd.docker.distribution.manifest.list.v2+json") ||
	    (!type[0] && json_get(&j, 0, "manifests") >= 0)) {
		if (pick_platform(&j, child) < 0)
			goto out;
		json_free(&j);
		free(body);
		/* 用 digest 下載，所以一定要驗證內容和 digest 相符 */
		if (fetch_manifest(p, child, child, &body, &len, &j, type,
				   digest) < 0)
			goto out;
	}
	if (!media_type_is(type, "application/vnd.oci.image.manifest.v1+json",
			   "application/vnd.docker.distribution.manifest.v2+json") &&
	    !(!type[0] && json_get(&j, 0, "layers") >= 0)) {
		log_error("unsupported manifest type \"%s\"", type);
		goto out;
	}

	/* 設定檔 → 每個 layer 的 diff_id */
	if (json_string(&j, json_get(&j, json_get(&j, 0, "config"), "digest"),
			config, sizeof(config)) < 0 || !digest_valid(config) ||
	    !json_int(&j, json_get(&j, json_get(&j, 0, "config"), "size"),
		      &config_size)) {
		log_error("invalid manifest: no config");
		goto out;
	}
	if (pull_config(p, config, config_size) < 0)
		goto out;
	memset(&img, 0, sizeof(img));
	snprintf(img.config, sizeof(img.config), "%s", config);
	ok = load_config(p->rootless, &img, &diff_ids) == 0;
	image_free(&img);
	if (!ok)
		goto out;

	layers = json_get(&j, 0, "layers");
	n = json_len(&j, layers);
	for (i = 0; diff_ids[i]; i++)
		;
	if (n <= 0 || n != i) {
		log_error("invalid image: %d layers but %d diff_ids", n, i);
		goto out;
	}
	for (i = 0; i < n; i++)
		if (pull_layer(p, &j, json_at(&j, layers, i), diff_ids[i]) < 0)
			goto out;

	/* 最後才存 manifest、寫進 repositories：中途失敗不會留下壞掉的映像檔 */
	if (store_blob(p, digest, body, len) < 0 ||
	    set_repo(p->rootless, name, digest) < 0)
		goto out;
	fprintf(p->out, "Digest: %s\n", digest);
	fprintf(p->out, "Pulled %s (image ID %.12s)\n", name, config + 7);
	ret = 0;
out:
	free_strings(diff_ids);
	json_free(&j);
	free(body);
	return ret;
}

int image_pull(bool rootless, const char *name, FILE *out)
{
	struct puller p = { .out = out, .rootless = rootless };
	char full[IMAGE_NAME_MAX], dir[PATH_MAX];
	int lock, ret = -1;

	if (ref_parse(name, &p.ref) < 0)
		return -1;
	ref_format(&p.ref, full, sizeof(full));

	lock = image_lock(rootless, LOCK_EX);
	if (lock < 0)
		return -1;
	if (image_path(rootless, "blobs/sha256", NULL, dir) < 0 ||
	    mkdir_p(dir, 0700) < 0 ||
	    image_path(rootless, "layers", NULL, dir) < 0 ||
	    mkdir_p(dir, 0700) < 0 ||
	    image_path(rootless, "tmp", NULL, dir) < 0 ||
	    mkdir_p(dir, 0700) < 0 ||
	    snprintf(p.tmpdir, sizeof(p.tmpdir), "%s/pull-XXXXXX", dir) >=
		    PATH_MAX || !mkdtemp(p.tmpdir)) {
		log_errno("create the image directories");
		goto out;
	}

	registry_init(&p.reg, &p.ref, p.tmpdir);
	ret = pull(&p, full);
	registry_free(&p.reg);
	remove_tree(p.tmpdir);
out:
	close(lock);
	return ret;
}

/* ------------------------------------------------------------------------ */
/* rmi 與垃圾回收                                                            */
/* ------------------------------------------------------------------------ */

/* 還要保留的 digest（manifest、設定檔、layer 的 diff_id） */
struct keep {
	char (*digests)[DIGEST_LEN + 1];
	size_t count, cap;
};

static int keep_add(struct keep *k, const char *digest)
{
	char (*grown)[DIGEST_LEN + 1];

	if (k->count == k->cap) {
		k->cap = k->cap ? k->cap * 2 : 64;
		grown = realloc(k->digests, k->cap * sizeof(*grown));
		if (!grown)
			return -1;
		k->digests = grown;
	}
	snprintf(k->digests[k->count++], DIGEST_LEN + 1, "%s", digest);
	return 0;
}

static bool keep_has(const struct keep *k, const char *hex)
{
	for (size_t i = 0; i < k->count; i++)
		if (strcmp(k->digests[i] + 7, hex) == 0)
			return true;
	return false;
}

/*
 * 一個 manifest 用到的所有東西都標成「要保留」。讀不到的部分（例如映像檔
 * 已經壞掉）就略過，能留的都留著。
 */
static int keep_image(bool rootless, struct keep *k, const char *manifest)
{
	char **diff_ids = NULL;
	struct image img;
	long long size;
	int ret = -1;

	memset(&img, 0, sizeof(img));
	if (keep_add(k, manifest) < 0)
		return -1;
	if (read_manifest(rootless, manifest, img.config, &size) < 0)
		return 0;
	if (keep_add(k, img.config) < 0)
		goto out;
	if (load_config(rootless, &img, &diff_ids) < 0) {
		ret = 0;
		goto out;
	}
	for (int i = 0; diff_ids[i]; i++)
		if (keep_add(k, diff_ids[i]) < 0)
			goto out;
	ret = 0;
out:
	free_strings(diff_ids);
	image_free(&img);
	return ret;
}

/* 刪掉 dir 裡不在 k 裡的項目（名字是 digest 的 hex） */
static void sweep(const char *dir, const struct keep *k, bool *deleted)
{
	char path[PATH_MAX];
	struct dirent *e;
	DIR *d = opendir(dir);

	if (!d)
		return;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || keep_has(k, e->d_name))
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >=
		    PATH_MAX)
			continue;
		if (remove_tree(path) < 0)
			log_errno("warning: could not remove %s", path);
		else
			*deleted = true;
	}
	closedir(d);
}

/*
 * 標記再清除（mark and sweep）：所有名稱和容器用到的映像檔都標成要保留，
 * 其他的 blob 和 layer 都刪掉。呼叫時要拿著 LOCK_EX，所以也沒有 pull 在
 * 進行，tmp/ 裡的東西都是之前中斷的殘骸，一起清掉。
 */
static int collect_garbage(bool rootless, const struct repo_entry *repos,
			   size_t nrepos, const struct container_state *cts,
			   size_t ncts, bool *deleted)
{
	struct keep k = { 0 };
	char dir[PATH_MAX];
	size_t i;
	int ret = -1;

	for (i = 0; i < nrepos; i++)
		if (keep_image(rootless, &k, repos[i].digest) < 0)
			goto out;
	for (i = 0; i < ncts; i++)
		if (cts[i].image[0] &&
		    keep_image(rootless, &k, cts[i].image) < 0)
			goto out;

	if (image_path(rootless, "blobs/sha256", NULL, dir) == 0)
		sweep(dir, &k, deleted);
	if (image_path(rootless, "layers", NULL, dir) == 0)
		sweep(dir, &k, deleted);
	if (image_path(rootless, "tmp", NULL, dir) == 0) {
		struct keep none = { 0 };
		bool ignored = false;

		sweep(dir, &none, &ignored);
	}
	ret = 0;
out:
	free(k.digests);
	return ret;
}

int image_remove(bool rootless, const char *name)
{
	struct container_state *cts = NULL;
	struct repo_entry *repos = NULL;
	struct image_ref ref;
	char full[IMAGE_NAME_MAX], digest[DIGEST_LEN + 1];
	size_t nrepos, ncts = 0, i, found;
	bool shared = false, deleted = false;
	int lock, ret = -1;

	if (ref_parse(name, &ref) < 0)
		return -1;
	ref_format(&ref, full, sizeof(full));

	lock = image_lock(rootless, LOCK_EX);
	if (lock < 0)
		return -1;
	if (read_repos(rootless, &repos, &nrepos) < 0 ||
	    state_list(rootless, &cts, &ncts) < 0)
		goto out;

	for (found = 0; found < nrepos; found++)
		if (strcmp(repos[found].name, full) == 0)
			break;
	if (found == nrepos) {
		log_error("no such image: %s", name);
		goto out;
	}
	snprintf(digest, sizeof(digest), "%s", repos[found].digest);
	for (i = 0; i < nrepos; i++)
		if (i != found && strcmp(repos[i].digest, digest) == 0)
			shared = true;

	/* 只剩這個名稱指向它時，有容器在用就不能刪（layer 是容器的 lowerdir） */
	if (!shared) {
		for (i = 0; i < ncts; i++) {
			if (strcmp(cts[i].image, digest) == 0) {
				log_error("image %s is used by container %s; "
					  "remove the container first (minibox "
					  "rm)", name, cts[i].name[0] ?
					  cts[i].name : cts[i].id);
				goto out;
			}
		}
	}

	memmove(&repos[found], &repos[found + 1],
		(nrepos - found - 1) * sizeof(*repos));
	nrepos--;
	if (write_repos(rootless, repos, nrepos) < 0)
		goto out;
	printf("Untagged: %s\n", full);

	if (collect_garbage(rootless, repos, nrepos, cts, ncts, &deleted) < 0)
		goto out;
	if (deleted)
		printf("Deleted: %s\n", digest);
	ret = 0;
out:
	free(repos);
	free(cts);
	close(lock);
	return ret;
}
