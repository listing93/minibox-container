/*
 * json.c - 遞迴下降的 JSON 解析器（RFC 8259）。
 *
 * 解析的內容來自網路，所以每一步都檢查邊界：巢狀深度有上限（避免
 * 用很深的 [[[[...]]]] 把堆疊用完），字串裡的控制字元和不合法的跳脫
 * 都算錯誤，解析完後面不能還有多餘的東西。
 */
#include "json.h"
#include "util.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 64

struct parser {
	const char *s;
	size_t len, pos;
	struct json *j;
	int depth;
};

static void skip_ws(struct parser *p)
{
	while (p->pos < p->len &&
	       (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' ||
		p->s[p->pos] == '\n' || p->s[p->pos] == '\r'))
		p->pos++;
}

static int new_token(struct parser *p, enum json_type type)
{
	struct json *j = p->j;
	struct json_token *grown;

	if (j->count == j->cap) {
		int cap = j->cap ? j->cap * 2 : 64;

		grown = realloc(j->tok, (size_t)cap * sizeof(*grown));
		if (!grown)
			return -1;
		j->tok = grown;
		j->cap = cap;
	}
	j->tok[j->count] = (struct json_token){
		.type = type, .start = p->pos, .end = p->pos,
	};
	return j->count++;
}

static bool is_hex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
	       (c >= 'A' && c <= 'F');
}

static int parse_string(struct parser *p)
{
	int t = new_token(p, JSON_STRING);

	if (t < 0)
		return -1;
	p->pos++; /* 開頭的 '"' */
	p->j->tok[t].start = p->pos;

	while (p->pos < p->len) {
		unsigned char c = (unsigned char)p->s[p->pos];

		if (c == '"') {
			p->j->tok[t].end = p->pos++;
			p->j->tok[t].next = p->j->count;
			return 0;
		}
		if (c < 0x20) /* 字串裡不能直接出現控制字元 */
			return -1;
		if (c == '\\') {
			if (p->pos + 1 >= p->len ||
			    !strchr("\"\\/bfnrtu", p->s[p->pos + 1]))
				return -1;
			if (p->s[p->pos + 1] == 'u') {
				if (p->pos + 6 > p->len)
					return -1;
				for (int i = 2; i < 6; i++)
					if (!is_hex(p->s[p->pos + i]))
						return -1;
				p->pos += 6;
				continue;
			}
			p->pos += 2;
			continue;
		}
		p->pos++;
	}
	return -1; /* 沒有結尾的 '"' */
}

static bool digit(struct parser *p)
{
	return p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9';
}

/* -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
static int parse_number(struct parser *p)
{
	int t = new_token(p, JSON_NUMBER);

	if (t < 0)
		return -1;
	if (p->s[p->pos] == '-')
		p->pos++;
	if (!digit(p))
		return -1;
	if (p->s[p->pos] == '0')
		p->pos++;
	else
		while (digit(p))
			p->pos++;
	if (p->pos < p->len && p->s[p->pos] == '.') {
		p->pos++;
		if (!digit(p))
			return -1;
		while (digit(p))
			p->pos++;
	}
	if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
		p->pos++;
		if (p->pos < p->len &&
		    (p->s[p->pos] == '+' || p->s[p->pos] == '-'))
			p->pos++;
		if (!digit(p))
			return -1;
		while (digit(p))
			p->pos++;
	}
	p->j->tok[t].end = p->pos;
	p->j->tok[t].next = p->j->count;
	return 0;
}

static int parse_literal(struct parser *p, const char *word,
			 enum json_type type)
{
	size_t n = strlen(word);
	int t;

	if (p->len - p->pos < n || memcmp(p->s + p->pos, word, n) != 0)
		return -1;
	t = new_token(p, type);
	if (t < 0)
		return -1;
	p->pos += n;
	p->j->tok[t].end = p->pos;
	p->j->tok[t].next = p->j->count;
	return 0;
}

static int parse_value(struct parser *p);

/* 物件或陣列。物件的每個成員是「字串 key + 值」。 */
static int parse_container(struct parser *p, bool object)
{
	char close = object ? '}' : ']';
	int t = new_token(p, object ? JSON_OBJECT : JSON_ARRAY);

	if (t < 0 || ++p->depth > MAX_DEPTH)
		return -1;
	p->pos++;
	skip_ws(p);
	if (p->pos < p->len && p->s[p->pos] == close) {
		p->pos++;
	} else {
		for (;;) {
			skip_ws(p);
			if (object) {
				if (p->pos >= p->len || p->s[p->pos] != '"' ||
				    parse_string(p) < 0)
					return -1;
				skip_ws(p);
				if (p->pos >= p->len || p->s[p->pos] != ':')
					return -1;
				p->pos++;
			}
			if (parse_value(p) < 0)
				return -1;
			p->j->tok[t].size++;

			skip_ws(p);
			if (p->pos >= p->len)
				return -1;
			if (p->s[p->pos] == ',') {
				p->pos++;
				continue;
			}
			if (p->s[p->pos] != close)
				return -1;
			p->pos++;
			break;
		}
	}
	p->depth--;
	p->j->tok[t].end = p->pos;
	p->j->tok[t].next = p->j->count;
	return 0;
}

static int parse_value(struct parser *p)
{
	skip_ws(p);
	if (p->pos >= p->len)
		return -1;

	switch (p->s[p->pos]) {
	case '{':
		return parse_container(p, true);
	case '[':
		return parse_container(p, false);
	case '"':
		return parse_string(p);
	case 't':
		return parse_literal(p, "true", JSON_TRUE);
	case 'f':
		return parse_literal(p, "false", JSON_FALSE);
	case 'n':
		return parse_literal(p, "null", JSON_NULL);
	default:
		return parse_number(p);
	}
}

int json_parse(struct json *j, const char *text, size_t len)
{
	struct parser p = { .s = text, .len = len, .j = j };

	memset(j, 0, sizeof(*j));
	j->text = text;
	if (parse_value(&p) == 0) {
		skip_ws(&p);
		if (p.pos == p.len)
			return 0;
	}
	log_error("invalid JSON (near byte %zu)", p.pos);
	json_free(j);
	return -1;
}

void json_free(struct json *j)
{
	free(j->tok);
	j->tok = NULL;
	j->count = j->cap = 0;
}

int json_len(const struct json *j, int tok)
{
	if (tok < 0 || tok >= j->count ||
	    (j->tok[tok].type != JSON_OBJECT && j->tok[tok].type != JSON_ARRAY))
		return -1;
	return j->tok[tok].size;
}

int json_at(const struct json *j, int arr, int index)
{
	int i, k;

	if (json_len(j, arr) < 0 || j->tok[arr].type != JSON_ARRAY ||
	    index < 0 || index >= j->tok[arr].size)
		return -1;
	for (i = arr + 1, k = 0; k < index; k++)
		i = j->tok[i].next;
	return i;
}

int json_get(const struct json *j, int obj, const char *key)
{
	char name[256];
	int i, k;

	if (json_len(j, obj) < 0 || j->tok[obj].type != JSON_OBJECT)
		return -1;
	for (i = obj + 1, k = 0; k < j->tok[obj].size; k++) {
		/* i 是 key，i + 1 是值 */
		if (json_string(j, i, name, sizeof(name)) == 0 &&
		    strcmp(name, key) == 0)
			return i + 1;
		i = j->tok[i + 1].next;
	}
	return -1;
}

static unsigned hex4(const char *s)
{
	unsigned v = 0;

	for (int i = 0; i < 4; i++) {
		char c = s[i];

		v = v * 16 + (unsigned)(c <= '9' ? c - '0' :
					(c | 0x20) - 'a' + 10);
	}
	return v;
}

/* 把 Unicode 碼位寫成 UTF-8。回傳寫入的位元組數，空間不夠回傳 0。 */
static size_t put_utf8(char *out, size_t room, uint32_t cp)
{
	if (cp < 0x80 && room >= 1) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800 && room >= 2) {
		out[0] = (char)(0xc0 | cp >> 6);
		out[1] = (char)(0x80 | (cp & 0x3f));
		return 2;
	}
	if (cp < 0x10000 && room >= 3) {
		out[0] = (char)(0xe0 | cp >> 12);
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[2] = (char)(0x80 | (cp & 0x3f));
		return 3;
	}
	if (cp >= 0x10000 && room >= 4) {
		out[0] = (char)(0xf0 | cp >> 18);
		out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
		out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[3] = (char)(0x80 | (cp & 0x3f));
		return 4;
	}
	return 0;
}

int json_string(const struct json *j, int tok, char *out, size_t size)
{
	const char *s, *end;
	size_t used = 0, n;
	uint32_t cp;

	if (tok < 0 || tok >= j->count || j->tok[tok].type != JSON_STRING ||
	    size == 0)
		return -1;
	s = j->text + j->tok[tok].start;
	end = j->text + j->tok[tok].end;

	while (s < end) {
		if (*s != '\\') {
			if (used + 1 >= size)
				return -1;
			out[used++] = *s++;
			continue;
		}
		/* 跳脫字元：解析時已經檢查過格式 */
		switch (s[1]) {
		case 'b': cp = '\b'; break;
		case 'f': cp = '\f'; break;
		case 'n': cp = '\n'; break;
		case 'r': cp = '\r'; break;
		case 't': cp = '\t'; break;
		case 'u':
			cp = hex4(s + 2);
			/* UTF-16 的代理對：😀 合起來才是一個字元 */
			if (cp >= 0xd800 && cp <= 0xdbff && end - s >= 12 &&
			    s[6] == '\\' && s[7] == 'u') {
				uint32_t low = hex4(s + 8);

				if (low >= 0xdc00 && low <= 0xdfff) {
					cp = 0x10000 + ((cp - 0xd800) << 10) +
					     (low - 0xdc00);
					s += 6;
				}
			}
			if (cp == 0 || (cp >= 0xd800 && cp <= 0xdfff))
				return -1;
			n = put_utf8(out + used, size - 1 - used, cp);
			if (n == 0)
				return -1;
			used += n;
			s += 6;
			continue;
		default: /* " \ / */
			cp = (unsigned char)s[1];
			break;
		}
		if (used + 1 >= size)
			return -1;
		out[used++] = (char)cp;
		s += 2;
	}
	out[used] = '\0';
	return 0;
}

char *json_strdup(const struct json *j, int tok)
{
	size_t size;
	char *out;

	if (tok < 0 || tok >= j->count || j->tok[tok].type != JSON_STRING)
		return NULL;
	/* 解碼後不會比原文長 */
	size = j->tok[tok].end - j->tok[tok].start + 1;
	out = malloc(size);
	if (!out)
		return NULL;
	if (json_string(j, tok, out, size) < 0) {
		free(out);
		return NULL;
	}
	return out;
}

bool json_int(const struct json *j, int tok, long long *out)
{
	char buf[32];
	size_t len;
	char *end;

	if (tok < 0 || tok >= j->count || j->tok[tok].type != JSON_NUMBER)
		return false;
	len = j->tok[tok].end - j->tok[tok].start;
	if (len == 0 || len >= sizeof(buf))
		return false;
	memcpy(buf, j->text + j->tok[tok].start, len);
	buf[len] = '\0';
	if (strpbrk(buf, ".eE"))
		return false;
	errno = 0;
	*out = strtoll(buf, &end, 10);
	return errno == 0 && *end == '\0';
}
