/*
 * registry.c - 和 OCI / Docker registry 溝通（Distribution API v2）。
 *
 * 下載一個映像檔只需要兩種 GET：
 *
 *   GET /v2/<repo>/manifests/<tag 或 digest>   映像檔的「目錄」（JSON）
 *   GET /v2/<repo>/blobs/<digest>               設定檔、layer 的內容
 *
 * 公開的映像檔也要 token（匿名的）。流程：
 *
 *   1. 直接 GET，registry 回 401，WWW-Authenticate header 寫著去哪裡拿 token：
 *      Bearer realm="https://auth.docker.io/token",service="...",scope="..."
 *   2. GET <realm>?service=...&scope=...，回傳 {"token": "..."}
 *   3. 帶著 Authorization: Bearer <token> 重新 GET
 *
 * HTTPS（TLS）交給 curl 指令處理，其他都在這裡：HTTP header 的解析、token、
 * 錯誤處理和 digest 驗證。token 放在權限 0600 的檔案裡用 `curl -H @檔案`
 * 傳過去，不放在命令列：命令列在 /proc/<pid>/cmdline 裡，其他使用者看得到。
 */
#include "registry.h"
#include "json.h"
#include "sha256.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_DOMAIN   "docker.io"
#define DOCKER_HUB_HOST  "registry-1.docker.io"
#define MANIFEST_MAX     (4 * 1024 * 1024)

/* 我們看得懂的 manifest 格式（OCI 和 Docker 的 index / manifest） */
#define MANIFEST_ACCEPT                                         \
	"application/vnd.oci.image.index.v1+json, "                \
	"application/vnd.docker.distribution.manifest.list.v2+json, " \
	"application/vnd.oci.image.manifest.v1+json, "             \
	"application/vnd.docker.distribution.manifest.v2+json"

/* ------------------------------------------------------------------------ */
/* 名稱                                                                      */
/* ------------------------------------------------------------------------ */

bool digest_valid(const char *digest)
{
	size_t i;

	if (strncmp(digest, "sha256:", 7) != 0 || strlen(digest) != DIGEST_LEN)
		return false;
	for (i = 7; i < DIGEST_LEN; i++)
		if (!isdigit((unsigned char)digest[i]) &&
		    !(digest[i] >= 'a' && digest[i] <= 'f'))
			return false;
	return true;
}

/* repo 的每一段：小寫英數字，中間可以有 . _ - */
static bool repo_valid(const char *repo)
{
	const char *p = repo;
	bool start = true;

	if (!*repo)
		return false;
	for (; *p; p++) {
		if (islower((unsigned char)*p) || isdigit((unsigned char)*p)) {
			start = false;
		} else if (*p == '/' || *p == '.' || *p == '_' || *p == '-') {
			if (start) /* 每一段的開頭不能是分隔符號 */
				return false;
			start = (*p == '/');
		} else {
			return false;
		}
	}
	return !start;
}

static bool tag_valid(const char *tag)
{
	size_t i, len = strlen(tag);

	if (len == 0 || len > 128 || tag[0] == '.' || tag[0] == '-')
		return false;
	for (i = 0; i < len; i++)
		if (!isalnum((unsigned char)tag[i]) && !strchr("_.-", tag[i]))
			return false;
	return true;
}

static bool domain_valid(const char *domain)
{
	if (!*domain)
		return false;
	for (; *domain; domain++)
		if (!isalnum((unsigned char)*domain) && !strchr(".-:", *domain))
			return false;
	return true;
}

static int copy(char *dst, size_t size, const char *src, size_t len)
{
	if (len >= size)
		return -1;
	memcpy(dst, src, len);
	dst[len] = '\0';
	return 0;
}

int ref_parse(const char *name, struct image_ref *ref)
{
	char buf[IMAGE_NAME_MAX], repo[256];
	const char *at, *slash, *rest, *colon;
	size_t len;

	memset(ref, 0, sizeof(*ref));
	if (copy(buf, sizeof(buf), name, strlen(name)) < 0)
		goto invalid;

	/* @sha256:... */
	at = strchr(buf, '@');
	if (at) {
		if (!digest_valid(at + 1))
			goto invalid;
		strcpy(ref->digest, at + 1);
		buf[at - buf] = '\0';
	}

	/* 第一段有 "." 或 ":"（或是 localhost）才是 registry 的主機名稱 */
	slash = strchr(buf, '/');
	if (slash && (memchr(buf, '.', (size_t)(slash - buf)) ||
		      memchr(buf, ':', (size_t)(slash - buf)) ||
		      strncmp(buf, "localhost/", 10) == 0)) {
		if (copy(ref->domain, sizeof(ref->domain), buf,
			 (size_t)(slash - buf)) < 0)
			goto invalid;
		rest = slash + 1;
	} else {
		strcpy(ref->domain, DEFAULT_DOMAIN);
		rest = buf;
	}
	if (strcmp(ref->domain, "index.docker.io") == 0)
		strcpy(ref->domain, DEFAULT_DOMAIN);

	/* 最後一段裡的 ":" 是 tag */
	slash = strrchr(rest, '/');
	colon = strrchr(slash ? slash : rest, ':');
	len = colon ? (size_t)(colon - rest) : strlen(rest);
	if (copy(repo, sizeof(repo), rest, len) < 0)
		goto invalid;
	if (colon && copy(ref->tag, sizeof(ref->tag), colon + 1,
			  strlen(colon + 1)) < 0)
		goto invalid;

	/* Docker Hub 的官方映像檔放在 library/ 底下 */
	if (strcmp(ref->domain, DEFAULT_DOMAIN) == 0 && !strchr(repo, '/')) {
		if (snprintf(ref->repo, sizeof(ref->repo), "library/%s",
			     repo) >= (int)sizeof(ref->repo))
			goto invalid;
	} else {
		strcpy(ref->repo, repo);
	}

	if (!ref->tag[0] && !ref->digest[0])
		strcpy(ref->tag, "latest");
	if (!domain_valid(ref->domain) || !repo_valid(ref->repo) ||
	    (ref->tag[0] && !tag_valid(ref->tag)))
		goto invalid;
	return 0;

invalid:
	log_error("invalid image name \"%s\" (examples: alpine, alpine:3.20, "
		  "ghcr.io/org/app:v1, alpine@sha256:...)", name);
	return -1;
}

void ref_format(const struct image_ref *ref, char *out, size_t size)
{
	snprintf(out, size, "%s/%s%s%s%s%s", ref->domain, ref->repo,
		 ref->tag[0] ? ":" : "", ref->tag,
		 ref->digest[0] ? "@" : "", ref->digest);
}

/* ------------------------------------------------------------------------ */
/* HTTP（透過 curl）                                                         */
/* ------------------------------------------------------------------------ */

struct response {
	int status;
	char content_type[256];
	char auth[1024]; /* WWW-Authenticate */
};

void registry_init(struct registry *r, const struct image_ref *ref,
		   const char *tmpdir)
{
	memset(r, 0, sizeof(*r));
	r->ref = ref;
	snprintf(r->host, sizeof(r->host), "%s",
		 strcmp(ref->domain, DEFAULT_DOMAIN) == 0 ? DOCKER_HUB_HOST :
							     ref->domain);
	snprintf(r->tmpdir, sizeof(r->tmpdir), "%s", tmpdir);
}

void registry_free(struct registry *r)
{
	free(r->token);
	r->token = NULL;
}

static int tmp_path(const struct registry *r, const char *name, char *out)
{
	if (snprintf(out, PATH_MAX, "%s/%s", r->tmpdir, name) >= PATH_MAX) {
		log_error("path too long: %s/%s", r->tmpdir, name);
		return -1;
	}
	return 0;
}

/* 把 curl 要送出的 header 寫進一個只有自己讀得到的檔案 */
static int write_request_headers(const struct registry *r, const char *path,
				 const char *accept, bool auth)
{
	FILE *f;
	int fd, err;

	unlink(path);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0 || !(f = fdopen(fd, "w"))) {
		log_errno("create %s", path);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	fprintf(f, "Accept: %s\n", accept);
	if (auth && r->token)
		fprintf(f, "Authorization: Bearer %s\n", r->token);
	err = ferror(f);
	if (fclose(f) != 0 || err) {
		log_errno("write %s", path);
		return -1;
	}
	return 0;
}

/* 去掉字串頭尾的空白 */
static char *trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t')
		s++;
	end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
			   end[-1] == '\r'))
		*--end = '\0';
	return s;
}

/*
 * 解析 curl --dump-header 的輸出。跟著轉址走時會有好幾組 header，
 * 每組以 "HTTP/..." 開頭，要看的是最後一組。
 */
static int parse_response(const char *path, struct response *resp)
{
	char buf[65536], *line, *save, *colon, *name;

	memset(resp, 0, sizeof(*resp));
	if (read_file(path, buf, sizeof(buf)) < 0) {
		log_errno("read %s", path);
		return -1;
	}
	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "HTTP/", 5) == 0) {
			memset(resp, 0, sizeof(*resp));
			if (sscanf(line, "%*s %d", &resp->status) != 1)
				resp->status = 0;
			continue;
		}
		colon = strchr(line, ':');
		if (!colon)
			continue;
		*colon = '\0';
		name = trim(line);
		if (strcasecmp(name, "content-type") == 0)
			snprintf(resp->content_type, sizeof(resp->content_type),
				 "%s", trim(colon + 1));
		else if (strcasecmp(name, "www-authenticate") == 0)
			snprintf(resp->auth, sizeof(resp->auth), "%s",
				 trim(colon + 1));
	}
	if (resp->status == 0) {
		log_error("no HTTP response from the registry");
		return -1;
	}
	return 0;
}

/* GET url，內容存到 out。HTTP 錯誤（例如 404）不算失敗，看 resp->status。 */
static int http_get(struct registry *r, const char *url, const char *accept,
		    bool auth, const char *out, struct response *resp)
{
	char req[PATH_MAX], hdr[PATH_MAX], req_arg[PATH_MAX + 1];
	int rc;

	if (tmp_path(r, "request-headers", req) < 0 ||
	    tmp_path(r, "response-headers", hdr) < 0 ||
	    write_request_headers(r, req, accept, auth) < 0)
		return -1;
	snprintf(req_arg, sizeof(req_arg), "@%s", req);

	const char *argv[] = {
		"curl", "--silent", "--show-error", "--location",
		/* 只用 HTTPS，轉址（例如到 CDN）也一樣 */
		"--proto", "=https", "--proto-redir", "=https",
		"--max-redirs", "10", "--connect-timeout", "30",
		"--retry", "3", "--user-agent", "minibox",
		"--header", req_arg, "--dump-header", hdr, "--output", out,
		url, NULL,
	};

	rc = run_command(argv, false);
	unlink(req);
	if (rc == 127) {
		log_error("pulling images needs the curl command; install it "
			  "first (for example: sudo apt install curl)");
		return -1;
	}
	if (rc != 0) {
		log_error("download failed: %s (curl exit code %d)", url, rc);
		return -1;
	}
	return parse_response(hdr, resp);
}

/* URL 編碼：英數字和 -_.~ 以外的都換成 %XX */
static int url_encode(char *out, size_t size, const char *s)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t used = 0;

	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (isalnum(c) || strchr("-_.~", c)) {
			if (used + 1 >= size)
				return -1;
			out[used++] = (char)c;
		} else {
			if (used + 3 >= size)
				return -1;
			out[used++] = '%';
			out[used++] = hex[c >> 4];
			out[used++] = hex[c & 15];
		}
	}
	out[used] = '\0';
	return 0;
}

/* 從 WWW-Authenticate 裡取出 key="value" 的值 */
static bool auth_param(const char *header, const char *key, char *out,
		       size_t size)
{
	size_t klen = strlen(key), used = 0;
	const char *p = header;

	while ((p = strstr(p, key)) != NULL) {
		/* 要是完整的參數名稱，不是別的名稱的一部分 */
		if ((p == header || p[-1] == ' ' || p[-1] == ',') &&
		    p[klen] == '=' && p[klen + 1] == '"')
			break;
		p += klen;
	}
	if (!p)
		return false;
	for (p += klen + 2; *p && *p != '"'; p++) {
		if (*p == '\\' && p[1])
			p++;
		if (used + 1 >= size)
			return false;
		out[used++] = *p;
	}
	out[used] = '\0';
	return *p == '"';
}

/* token 只能是可見的 ASCII 字元，才不會在 header 檔裡多塞一行 */
static bool token_valid(const char *t)
{
	if (!*t)
		return false;
	for (; *t; t++)
		if (*t <= ' ' || *t > '~')
			return false;
	return true;
}

static int get_token(struct registry *r, const char *header)
{
	char realm[512], service[256], scope[512], enc_service[768],
		enc_scope[1536], url[4096], out[PATH_MAX], *body = NULL;
	struct response resp;
	struct json j;
	int tok, n, ret = -1;
	ssize_t len;

	if (strncasecmp(header, "Bearer ", 7) != 0 ||
	    !auth_param(header, "realm", realm, sizeof(realm))) {
		log_error("the registry %s needs a login, which minibox does "
			  "not support", r->host);
		return -1;
	}
	if (!auth_param(header, "service", service, sizeof(service)))
		service[0] = '\0';
	if (!auth_param(header, "scope", scope, sizeof(scope)))
		snprintf(scope, sizeof(scope), "repository:%s:pull",
			 r->ref->repo);
	if (url_encode(enc_service, sizeof(enc_service), service) < 0 ||
	    url_encode(enc_scope, sizeof(enc_scope), scope) < 0)
		goto too_long;
	n = snprintf(url, sizeof(url), "%s%cservice=%s&scope=%s", realm,
		     strchr(realm, '?') ? '&' : '?', enc_service, enc_scope);
	if (n < 0 || n >= (int)sizeof(url))
		goto too_long;

	if (tmp_path(r, "token.json", out) < 0 ||
	    http_get(r, url, "application/json", false, out, &resp) < 0)
		return -1;
	if (resp.status != 200) {
		log_error("could not get a token from %s (HTTP %d)", realm,
			  resp.status);
		goto out;
	}

	body = malloc(65536);
	if (!body) {
		log_errno("malloc");
		goto out;
	}
	len = read_file(out, body, 65536);
	if (len < 0 || json_parse(&j, body, (size_t)len) < 0) {
		log_error("invalid token response from %s", realm);
		goto out;
	}
	tok = json_get(&j, 0, "token");
	if (tok < 0)
		tok = json_get(&j, 0, "access_token");
	r->token = json_strdup(&j, tok);
	json_free(&j);
	if (!r->token || !token_valid(r->token)) {
		log_error("invalid token response from %s", realm);
		free(r->token);
		r->token = NULL;
		goto out;
	}
	ret = 0;
out:
	unlink(out);
	free(body);
	return ret;

too_long:
	log_error("authentication parameters from %s are too long", r->host);
	return -1;
}

/* GET 一個 registry 上的路徑；需要 token 時自動去拿再重試一次 */
static int request(struct registry *r, const char *path, const char *accept,
		   const char *out, struct response *resp)
{
	char url[2048];

	if (snprintf(url, sizeof(url), "https://%s%s", r->host, path) >=
	    (int)sizeof(url)) {
		log_error("URL too long");
		return -1;
	}
	if (http_get(r, url, accept, true, out, resp) < 0)
		return -1;
	if (resp->status == 401 && !r->token && resp->auth[0]) {
		if (get_token(r, resp->auth) < 0 ||
		    http_get(r, url, accept, true, out, resp) < 0)
			return -1;
	}
	return 0;
}

static void report_status(const struct registry *r, int status,
			  const char *what)
{
	char name[IMAGE_NAME_MAX];

	ref_format(r->ref, name, sizeof(name));
	if (status == 401 || status == 403)
		log_error("access to %s denied: the image may not exist, or it "
			  "may be private", name);
	else if (status == 404)
		log_error("%s not found: %s", what, name);
	else if (status == 429)
		log_error("the registry's rate limit was reached; try again "
			  "later");
	else
		log_error("the registry returned HTTP %d for the %s of %s",
			  status, what, name);
}

/* ------------------------------------------------------------------------ */
/* manifest 與 blob                                                          */
/* ------------------------------------------------------------------------ */

int registry_get_manifest(struct registry *r, const char *reference,
			  char **body, size_t *len, char *type, size_t type_size)
{
	char path[1024], out[PATH_MAX], *semi;
	struct response resp;
	struct stat st;
	ssize_t n;

	*body = NULL;
	snprintf(path, sizeof(path), "/v2/%s/manifests/%s", r->ref->repo,
		 reference);
	if (tmp_path(r, "manifest", out) < 0 ||
	    request(r, path, MANIFEST_ACCEPT, out, &resp) < 0)
		return -1;
	if (resp.status != 200) {
		report_status(r, resp.status, "manifest");
		goto fail;
	}

	if (stat(out, &st) < 0 || st.st_size > MANIFEST_MAX) {
		log_error("manifest of %s is too large", reference);
		goto fail;
	}
	*body = malloc((size_t)st.st_size + 1);
	if (!*body) {
		log_errno("malloc");
		goto fail;
	}
	n = read_file(out, *body, (size_t)st.st_size + 1);
	if (n < 0 || n != st.st_size) {
		log_errno("read %s", out);
		goto fail;
	}
	*len = (size_t)n;

	/* "application/vnd.oci.image.index.v1+json; charset=utf-8" → 去掉參數 */
	snprintf(type, type_size, "%s", resp.content_type);
	semi = strchr(type, ';');
	if (semi)
		*semi = '\0';
	unlink(out);
	return 0;

fail:
	free(*body);
	*body = NULL;
	unlink(out);
	return -1;
}

int registry_get_blob(struct registry *r, const char *digest, long long size,
		      const char *path)
{
	char url_path[1024], hex[SHA256_HEX_LEN + 1];
	struct response resp;
	struct stat st;

	if (!digest_valid(digest)) {
		log_error("unsupported digest: %s", digest);
		return -1;
	}
	snprintf(url_path, sizeof(url_path), "/v2/%s/blobs/%s", r->ref->repo,
		 digest);
	if (request(r, url_path, "*/*", path, &resp) < 0)
		goto fail;
	if (resp.status != 200) {
		report_status(r, resp.status, "blob");
		goto fail;
	}

	/* 內容定址：大小和 SHA-256 都要對，不管它是從哪裡（例如 CDN）來的 */
	if (stat(path, &st) < 0 || (size >= 0 && st.st_size != size)) {
		log_error("%s: size does not match the manifest", digest);
		goto fail;
	}
	if (sha256_file(path, hex) < 0) {
		log_errno("read %s", path);
		goto fail;
	}
	if (strcmp(hex, digest + 7) != 0) {
		log_error("%s: content does not match its digest (got sha256:%s)",
			  digest, hex);
		goto fail;
	}
	return 0;

fail:
	unlink(path);
	return -1;
}
