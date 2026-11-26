// SPDX-License-Identifier: MIT
/*
 * n72-yt: YouTube search, stream addresses and thumbnails for the iPod
 * touch 2G (n72-ui's YouTube page), talking to YouTube's own InnerTube API
 * with libcurl. No yt-dlp: Python plus the JavaScript runtime its YouTube
 * extractor now needs for the signature and n challenges are far beyond
 * an ARM11 at 412 MHz with 113 MB of RAM.
 *
 *   n72-yt search QUERY            first page of videos
 *   n72-yt more TOKEN              the next page (token from a C line)
 *   n72-yt video ID [-q 240|360] [-a]
 *                                  details and stream addresses (-a: sound
 *                                  only)
 *   n72-yt download ID -o DIR [-q 240|360] [-a]
 *                                  download audio (and video) + thumbs to DIR
 *   n72-yt thumbs W H ID...        thumbnails as raw RGB565, W x H, in
 *                                  $N72_YT_CACHE (default /tmp/n72-yt)
 *
 * Output, one record a line, tab-separated fields (tabs and newlines in
 * texts become spaces; in D, a newline is written as "\n"):
 *   V id title channel duration views age      a search result
 *   C token                                     more results exist
 *   I title channel views length_s live         video details
 *   D description
 *   U video_url        A audio_url              streams (-a: A only)
 *   S WxH                                       the video stream's size
 *   T id                                        a thumbnail is ready
 *   E message                                   failed (exit status 1)
 *
 * Why these clients: search uses the mobile web client (MWEB: 1/8 of the
 * desktop client's JSON); the player uses the visionOS client, whose stream
 * addresses need neither a JavaScript challenge nor a PO token. It offers
 * separate video (H.264 Main, up to 1080p; the decoder here takes up to
 * 720x576) and audio (AAC) streams. googlevideo answers a request without
 * a byte range with 384 kB and then stalls; with one, at full speed, so
 * the addresses carry &range=0-END (a later Range header still wins).
 *
 * Every request carries a visitor id (visitorData, from the visitor_id
 * endpoint, kept in the cache for a day): without one the player answers
 * "Sign in to confirm you're not a bot" for many videos (yt-dlp gets one
 * from the watch page).
 *
 * Titles are folded to ASCII (accents dropped, emoji removed) because
 * n72-ui's fonts are ASCII; N72_YT_UTF8=1 keeps them as they are.
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <cjson/cJSON.h>
#include <turbojpeg.h>

#define YT_API		"https://www.youtube.com/youtubei/v1/"
#define MWEB_NAME	"MWEB"
#define MWEB_VER	"2.20260708.05.00"
#define MWEB_UA		"Mozilla/5.0 (iPhone; CPU iPhone OS 18_5 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.5 Mobile/15E148 Safari/604.1"
#define VOS_NAME	"VISIONOS"
#define VOS_ID		"101"
#define VOS_VER		"1.02"
#define VOS_UA		"Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15"
/* search filter: type = video (no channels, playlists, Shorts shelves) */
#define SEARCH_VIDEOS	"EgIQAQ%3D%3D"
/* the H.264 block: 720x576 at most (s5l8720-h264.c) */
#define DEC_MAX_W	720
#define DEC_MAX_H	576

static int utf8_out;
static char visitor[256];	/* visitorData: sent with every request once known */
static const char *hl = "en", *gl = "US";

/* ------------------------------------------------------------ output */

static char *field(const char *s, bool nl);

static void fail(const char *fmt, ...)
{
	char msg[512], *f;
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	f = field(msg, false);
	printf("E\t%s\n", f);
	exit(1);
}

/* One UTF-8 code point from *s (advanced); bad bytes come out as 0xfffd. */
static unsigned utf8_next(const unsigned char **s)
{
	const unsigned char *p = *s;
	unsigned c = *p++, n, i;

	if (c < 0x80)
		n = 0;
	else if ((c & 0xe0) == 0xc0)
		n = 1, c &= 0x1f;
	else if ((c & 0xf0) == 0xe0)
		n = 2, c &= 0x0f;
	else if ((c & 0xf8) == 0xf0)
		n = 3, c &= 0x07;
	else {
		*s = p;
		return 0xfffd;
	}
	for (i = 0; i < n; i++) {
		if ((*p & 0xc0) != 0x80) {
			*s = p;
			return 0xfffd;
		}
		c = c << 6 | (*p++ & 0x3f);
	}
	*s = p;
	return c;
}

/* An ASCII stand-in for code point @c (NULL: drop it). */
static const char *fold(unsigned c)
{
	/* U+00C0..U+017F: the Latin-1 and Latin Extended-A letters, unaccented */
	static const char lat[] =
		"AAAAAAACEEEEIIII" "DNOOOOOxOUUUUYTs" "aaaaaaaceeeeiiii" "dnooooo/ouuuuyty"
		"AaAaAaCcCcCcCcDd" "DdEeEeEeEeEeGgGg" "GgGgHhHhIiIiIiIi" "IiJjJjKkkLlLlLlL"
		"lLlNnNnNnnNnOoOo" "OoOoRrRrRrSsSsSs" "SsTtTtTtUuUuUuUu" "UuUuWwYyYZzZzZzs";
	static char one[2];

	if (c >= 0xc0 && c <= 0x17f) {
		one[0] = lat[c - 0xc0];
		one[1] = 0;
		if (c == 0xc6 || c == 0xe6)
			return c == 0xc6 ? "AE" : "ae";
		if (c == 0xdf)
			return "ss";
		if (c == 0x152 || c == 0x153)
			return c == 0x152 ? "OE" : "oe";
		return one;
	}
	switch (c) {
	case 0xa0: case 0x2002: case 0x2003: case 0x2009: case 0x200a: case 0x202f:
	case 0x3000:
		return " ";
	case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015:
	case 0x2212: case 0x30fc:
		return "-";
	case 0x2018: case 0x2019: case 0x201a: case 0x201b: case 0x2032: case 0xb4:
		return "'";
	case 0x201c: case 0x201d: case 0x201e: case 0x2033: case 0xab: case 0xbb:
		return "\"";
	case 0x2026: return "...";
	case 0x2022: case 0x00b7: case 0x30fb: case 0x2027: return "*";
	case 0xd7: return "x";
	case 0xa9: return "(c)";
	case 0xae: return "(R)";
	case 0x2122: return "TM";
	case 0xb0: return "o";
	case 0x20b9: return "Rs";
	case 0x20ac: return "EUR";
	case 0xa3: return "GBP";
	case 0xff5c: case 0x2502: case 0xa6: return "|";
	case 0x3010: case 0x300c: case 0x300e: case 0xff3b: return "[";
	case 0x3011: case 0x300d: case 0x300f: case 0xff3d: return "]";
	case 0xff08: return "(";
	case 0xff09: return ")";
	case 0xff1a: return ":";
	case 0xff01: return "!";
	case 0xff1f: return "?";
	case 0xff0c: case 0x3001: return ",";
	case 0x3002: return ".";
	}
	/* fullwidth ASCII */
	if (c >= 0xff01 && c <= 0xff5e) {
		one[0] = (char)(c - 0xff01 + '!');
		one[1] = 0;
		return one;
	}
	return NULL;
}

/* The script of a letter this font has no glyph for (NULL: not a letter). */
static const char *script_of(unsigned c)
{
	static const struct { unsigned lo, hi; const char *name; } t[] = {
		{ 0x370, 0x3ff, "Greek" }, { 0x400, 0x52f, "Cyrillic" },
		{ 0x590, 0x5ff, "Hebrew" }, { 0x600, 0x6ff, "Arabic" },
		{ 0x900, 0x97f, "Hindi" }, { 0x980, 0x9ff, "Bengali" },
		{ 0xa00, 0xa7f, "Punjabi" }, { 0xa80, 0xaff, "Gujarati" },
		{ 0xb00, 0xb7f, "Odia" }, { 0xb80, 0xbff, "Tamil" },
		{ 0xc00, 0xc7f, "Telugu" }, { 0xc80, 0xcff, "Kannada" },
		{ 0xd00, 0xd7f, "Malayalam" }, { 0xd80, 0xdff, "Sinhala" },
		{ 0xe00, 0xe7f, "Thai" }, { 0x1100, 0x11ff, "Korean" },
		{ 0x3040, 0x30ff, "Japanese" }, { 0x3400, 0x9fff, "Chinese" },
		{ 0xac00, 0xd7af, "Korean" },
	};

	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (c >= t[i].lo && c <= t[i].hi)
			return t[i].name;
	return NULL;
}

static bool punct_only(const char *w, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (isalnum((unsigned char)w[i]))
			return false;
	return true;
}

/*
 * After letters were dropped: the separators left between them go ("| | ,"
 * from a title half in Kannada), so do punctuation-only words at the ends
 * and a punctuation-only word after another.
 */
static void tidy(char *s)
{
	char *o = s, *p = s;
	bool prev_punct = true;		/* (none at the start) */

	while (*p) {
		size_t n = strcspn(p, " ");
		bool pu = punct_only(p, n);

		if (!(pu && prev_punct)) {
			if (o != s)
				*o++ = ' ';
			memmove(o, p, n);
			o += n;
			prev_punct = pu;
		}
		p += n;
		while (*p == ' ')
			p++;
	}
	*o = 0;
	/* a punctuation-only word left at the end */
	while ((p = strrchr(s, ' ')) && punct_only(p + 1, strlen(p + 1)))
		*p = 0;
	if (punct_only(s, strlen(s)))
		*s = 0;
}

/*
 * @s as a field: no tabs or line ends; folded to ASCII unless N72_YT_UTF8;
 * runs of spaces as one, none at the ends. @nl: newlines kept as "\n".
 * Returns a malloc'd string.
 */
static char *field(const char *s, bool nl)
{
	const unsigned char *p = (const unsigned char *)(s ? s : "");
	size_t cap = strlen((const char *)p) * 2 + 8, o = 0;
	char *out = malloc(cap);
	bool space = true;	/* (no leading spaces) */
	const char *script = NULL;
	int dropped = 0;

	if (!out)
		exit(1);
	while (*p && o + 8 < cap) {
		const unsigned char *start = p;
		unsigned c = utf8_next(&p);
		const char *rep = NULL;
		char tmp[2] = { 0, 0 };

		if (c == '\n' && nl) {
			while (o && out[o - 1] == ' ')
				o--;
			memcpy(out + o, "\\n", 2);
			o += 2;
			space = true;
			continue;
		}
		if (c == '\\' && nl) {
			memcpy(out + o, "\\\\", 2);
			o += 2;
			space = false;
			continue;
		}
		if (c == '\t' || c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029)
			c = ' ';
		if (c < 0x20 || c == 0x7f || c == 0xfffd || c == 0x200b || c == 0x200c ||
		    c == 0x200d || c == 0xfe0f || c == 0xfeff)
			continue;
		if (c < 0x80) {
			tmp[0] = (char)c;
			rep = tmp;
		} else if (utf8_out) {
			size_t n = p - start;

			memcpy(out + o, start, n);
			o += n;
			space = false;
			continue;
		} else {
			rep = fold(c);
		}
		if (!rep) {
			const char *sc = script_of(c);

			if (sc) {
				dropped++;
				if (!script)
					script = sc;
			}
			continue;
		}
		for (; *rep && o + 8 < cap; rep++) {
			if (*rep == ' ') {
				if (space)
					continue;
				space = true;
			} else {
				space = false;
			}
			out[o++] = *rep;
		}
	}
	while (o && out[o - 1] == ' ')
		o--;
	out[o] = 0;
	if (dropped && !nl) {
		int alnum = 0;

		tidy(out);
		for (char *q = out; *q; q++)
			alnum += isalnum((unsigned char)*q) != 0;
		/* nothing readable left: say which script it is in */
		if (alnum < 3 && cap > 40)
			snprintf(out, cap, "(in %s)", script);
	}
	return out;
}

static void put(const char *tag, int n, ...)
{
	va_list ap;

	fputs(tag, stdout);
	va_start(ap, n);
	while (n--) {
		char *f = field(va_arg(ap, const char *), false);

		putchar('\t');
		fputs(f, stdout);
		free(f);
	}
	va_end(ap);
	putchar('\n');
}

/* ------------------------------------------------------------ HTTP */

struct buf {
	char *p;
	size_t n, cap;
};

static size_t buf_write(char *d, size_t sz, size_t nm, void *ud)
{
	struct buf *b = ud;
	size_t n = sz * nm;

	if (b->n + n + 1 > b->cap) {
		size_t cap = (b->n + n + 1) * 2;
		char *p = realloc(b->p, cap);

		if (!p)
			return 0;
		b->p = p;
		b->cap = cap;
	}
	memcpy(b->p + b->n, d, n);
	b->n += n;
	b->p[b->n] = 0;
	return n;
}

static CURL *easy(const char *url, const char *ua, struct buf *b)
{
	CURL *c = curl_easy_init();

	if (!c)
		fail("No memory");
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_USERAGENT, ua);
	curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 40L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, buf_write);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, b);
	return c;
}

static const char *curl_why(CURLcode r)
{
	switch (r) {
	case CURLE_COULDNT_RESOLVE_HOST:
		return "No internet connection (cannot find YouTube)";
	case CURLE_COULDNT_CONNECT:
		return "Cannot reach YouTube";
	case CURLE_OPERATION_TIMEDOUT:
		return "YouTube did not answer in time";
	case CURLE_PEER_FAILED_VERIFICATION:
	case CURLE_SSL_CONNECT_ERROR:
		return "Secure connection failed (is the clock right?)";
	default:
		return curl_easy_strerror(r);
	}
}

/* POST @body to InnerTube @endpoint as client @name/@ver; the parsed answer. */
static cJSON *innertube(const char *endpoint, const char *name, const char *id,
			const char *ver, const char *ua, cJSON *body)
{
	struct curl_slist *h = NULL;
	struct buf b = { 0 };
	char url[256], hdr[320], *json;
	long code = 0;
	CURLcode r;
	cJSON *ans;
	CURL *c;

	snprintf(url, sizeof(url), YT_API "%s?prettyPrint=false", endpoint);
	c = easy(url, ua, &b);
	json = cJSON_PrintUnformatted(body);
	h = curl_slist_append(h, "Content-Type: application/json");
	h = curl_slist_append(h, "Origin: https://www.youtube.com");
	snprintf(hdr, sizeof(hdr), "X-YouTube-Client-Name: %s", id);
	h = curl_slist_append(h, hdr);
	snprintf(hdr, sizeof(hdr), "X-YouTube-Client-Version: %s", ver);
	h = curl_slist_append(h, hdr);
	if (visitor[0]) {
		snprintf(hdr, sizeof(hdr), "X-Goog-Visitor-Id: %s", visitor);
		h = curl_slist_append(h, hdr);
	}
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
	curl_easy_setopt(c, CURLOPT_POSTFIELDS, json);
	r = curl_easy_perform(c);
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(c);
	curl_slist_free_all(h);
	free(json);
	(void)name;
	if (r != CURLE_OK)
		fail("%s", curl_why(r));
	if (code == 429)
		fail("YouTube is limiting requests from this network; try again later");
	if (code != 200)
		fail("YouTube answered %ld", code);
	ans = b.p ? cJSON_ParseWithLength(b.p, b.n) : NULL;
	free(b.p);
	if (!ans)
		fail("Unexpected answer from YouTube");
	return ans;
}

static cJSON *context(const char *name, const char *ver, bool vos)
{
	cJSON *body = cJSON_CreateObject();
	cJSON *ctx = cJSON_AddObjectToObject(body, "context");
	cJSON *cl = cJSON_AddObjectToObject(ctx, "client");

	cJSON_AddStringToObject(cl, "clientName", name);
	cJSON_AddStringToObject(cl, "clientVersion", ver);
	if (vos) {
		cJSON_AddStringToObject(cl, "deviceMake", "Apple");
		cJSON_AddStringToObject(cl, "deviceModel", "RealityDevice17,1");
		cJSON_AddStringToObject(cl, "osName", "visionOS");
		cJSON_AddStringToObject(cl, "osVersion", "26.5.23O471");
	}
	cJSON_AddStringToObject(cl, "hl", hl);
	cJSON_AddStringToObject(cl, "gl", gl);
	if (visitor[0])
		cJSON_AddStringToObject(cl, "visitorData", visitor);
	return body;
}

static const char *cache_dir(void);
static const char *str(cJSON *o, const char *path);

/*
 * The visitor id: the cached one if under a day old, else a new one from
 * YouTube (@fresh: a new one regardless, after a bot check).
 */
static void visitor_get(bool fresh)
{
	char path[256];
	struct stat st;
	cJSON *body, *ans;
	const char *v;
	FILE *f;

	snprintf(path, sizeof(path), "%s/visitor", cache_dir());
	if (!fresh && !stat(path, &st) && time(NULL) - st.st_mtime < 24 * 3600 &&
	    (f = fopen(path, "r"))) {
		if (fgets(visitor, sizeof(visitor), f))
			visitor[strcspn(visitor, "\r\n")] = 0;
		fclose(f);
		if (visitor[0])
			return;
	}
	visitor[0] = 0;
	body = context(MWEB_NAME, MWEB_VER, false);
	ans = innertube("visitor_id", MWEB_NAME, "2", MWEB_VER, MWEB_UA, body);
	cJSON_Delete(body);
	v = str(ans, "responseContext.visitorData");
	if (v && strlen(v) < sizeof(visitor) && !strpbrk(v, "\r\n\t\"")) {
		snprintf(visitor, sizeof(visitor), "%s", v);
		mkdir(cache_dir(), 0755);
		f = fopen(path, "w");
		if (f) {
			fprintf(f, "%s\n", visitor);
			fclose(f);
		}
	}
	cJSON_Delete(ans);
}

/* ------------------------------------------------------------ JSON */

static cJSON *get(cJSON *o, const char *path)	/* "a.b.c" */
{
	char key[64];

	while (o && *path) {
		size_t n = strcspn(path, ".");

		if (n >= sizeof(key))
			return NULL;
		memcpy(key, path, n);
		key[n] = 0;
		o = cJSON_IsArray(o) ? cJSON_GetArrayItem(o, atoi(key)) :
				       cJSON_GetObjectItemCaseSensitive(o, key);
		path += n;
		if (*path == '.')
			path++;
	}
	return o;
}

static const char *str(cJSON *o, const char *path)
{
	o = get(o, path);
	return cJSON_IsString(o) ? o->valuestring : NULL;
}

/* A YouTube text: {simpleText} or {runs: [{text}...]}, into @out. */
static const char *text(cJSON *o, char *out, size_t len)
{
	cJSON *runs, *r;
	size_t n = 0;

	out[0] = 0;
	if (!o)
		return out;
	if (cJSON_IsString(get(o, "simpleText"))) {
		snprintf(out, len, "%s", str(o, "simpleText"));
		return out;
	}
	runs = get(o, "runs");
	cJSON_ArrayForEach(r, runs) {
		const char *t = str(r, "text");

		if (t && n + 1 < len)
			n += snprintf(out + n, len - n, "%s", t);
		if (n >= len)
			n = len - 1;
	}
	return out;
}

/* Every object under key @key anywhere in @o, to @cb. */
static void walk(cJSON *o, const char *key, void (*cb)(cJSON *))
{
	cJSON *c;

	if (!o)
		return;
	for (c = o->child; c; c = c->next) {
		if (c->string && !strcmp(c->string, key)) {
			cb(c);
			continue;
		}
		if (cJSON_IsObject(c) || cJSON_IsArray(c))
			walk(c, key, cb);
	}
}

/* ------------------------------------------------------------ search */

static int n_results;
static char cont[1024];

static void result(cJSON *v)
{
	char title[512], chan[160], len[32], views[64], age[64];
	const char *id = str(v, "videoId");
	cJSON *b;

	if (!id)
		return;
	text(get(v, "headline"), title, sizeof(title));
	if (!title[0])
		text(get(v, "title"), title, sizeof(title));
	text(get(v, "shortBylineText"), chan, sizeof(chan));
	text(get(v, "lengthText"), len, sizeof(len));
	text(get(v, "shortViewCountText"), views, sizeof(views));
	text(get(v, "publishedTimeText"), age, sizeof(age));
	if (!len[0]) {
		/* no length: a live stream (or an upcoming one) */
		snprintf(len, sizeof(len), "LIVE");
		cJSON_ArrayForEach(b, get(v, "thumbnailOverlays")) {
			const char *st = str(b, "thumbnailOverlayTimeStatusRenderer.style");

			if (st && !strcmp(st, "UPCOMING"))
				snprintf(len, sizeof(len), "SOON");
		}
	}
	put("V", 6, id, title, chan, len, views, age);
	n_results++;
}

/* The first object under key @key anywhere in @o (depth first). */
static cJSON *find(cJSON *o, const char *key)
{
	cJSON *c, *r;

	if (!o)
		return NULL;
	for (c = o->child; c; c = c->next) {
		if (c->string && !strcmp(c->string, key))
			return c;
		if ((cJSON_IsObject(c) || cJSON_IsArray(c)) && (r = find(c, key)))
			return r;
	}
	return NULL;
}

/*
 * The newer result layout (lockupViewModel), which YouTube serves to some
 * visitor ids instead of videoWithContextRenderer: the title, a thumbnail
 * badge with the length, and a byline row of parts: the channel (with its
 * avatar), views ("15M", a play icon) and age ("10y ago").
 */
static void lockup(cJSON *v)
{
	char len[32] = "", chan[160] = "", views[64] = "", age[64] = "";
	const char *id = str(v, "contentId"), *type = str(v, "contentType"), *title;
	cJSON *badge, *row, *part;
	int k = 0;

	if (!id || (type && strcmp(type, "LOCKUP_CONTENT_TYPE_VIDEO")))
		return;		/* (playlists, channels, Shorts shelves) */
	title = str(v, "metadata.lockupMetadataViewModel.title.content");
	badge = find(get(v, "contentImage"), "thumbnailBadgeViewModel");
	if (badge) {
		const char *t = str(badge, "text"), *st = str(badge, "badgeStyle");

		if (st && strstr(st, "LIVE"))
			snprintf(len, sizeof(len), "LIVE");
		else if (t)
			snprintf(len, sizeof(len), "%s", t);
	}
	if (!len[0])
		snprintf(len, sizeof(len), "LIVE");	/* (no length: live or upcoming) */
	row = get(v, "metadata.lockupMetadataViewModel.metadata.contentMetadataViewModel."
		  "metadataRows.0.metadataParts");
	cJSON_ArrayForEach(part, row) {
		const char *t = str(part, "avatarStack.avatarStackViewModel.text.content");
		const char *icon = str(part, "leadingIcon.name");

		if (t) {
			snprintf(chan, sizeof(chan), "%s", t);
			continue;
		}
		t = str(part, "text.content");
		if (!t)
			continue;
		if (icon && strstr(icon, "PLAY"))
			snprintf(views, sizeof(views), "%s views", t);
		else if (!chan[0] && k == 0)
			snprintf(chan, sizeof(chan), "%s", t);
		else if (!views[0])
			snprintf(views, sizeof(views), "%s", t);
		else
			snprintf(age, sizeof(age), "%s", t);
		k++;
	}
	put("V", 6, id, title, chan, len, views, age);
	n_results++;
}

static void token(cJSON *c)
{
	const char *t = str(c, "token");

	if (t && strlen(t) < sizeof(cont))
		snprintf(cont, sizeof(cont), "%s", t);
}

static int cmd_search(const char *query, const char *more)
{
	cJSON *body, *ans;

	visitor_get(false);
	body = context(MWEB_NAME, MWEB_VER, false);

	if (more) {
		cJSON_AddStringToObject(body, "continuation", more);
	} else {
		cJSON_AddStringToObject(body, "query", query);
		cJSON_AddStringToObject(body, "params", SEARCH_VIDEOS);
	}
	ans = innertube("search", MWEB_NAME, "2", MWEB_VER, MWEB_UA, body);
	cJSON_Delete(body);
	walk(ans, "videoWithContextRenderer", result);
	if (!n_results)
		walk(ans, "lockupViewModel", lockup);
	if (!n_results)	/* (the desktop renderer, should MWEB change) */
		walk(ans, "videoRenderer", result);
	walk(ans, "continuationCommand", token);
	if (cont[0] && n_results)
		put("C", 1, cont);
	cJSON_Delete(ans);
	if (!n_results && !more)
		fail("No videos found");
	return 0;
}

/* ------------------------------------------------------------ video */

static int sz16(int v)
{
	return (v + 15) & ~15;
}

static bool vid_id_ok(const char *id)
{
	size_t n = id ? strlen(id) : 0;

	if (n < 6 || n > 15)
		return false;
	for (; *id; id++)
		if (!isalnum((unsigned char)*id) && *id != '-' && *id != '_')
			return false;
	return true;
}

static cJSON *player_fetch(const char *id)
{
	cJSON *body, *ans = NULL;
	const char *st, *why;

	if (!vid_id_ok(id))
		fail("Not a video id");
	for (int attempt = 0; attempt < 2; attempt++) {
		const char *r;

		visitor_get(attempt > 0);
		body = context(VOS_NAME, VOS_VER, true);
		cJSON_AddStringToObject(body, "videoId", id);
		cJSON_AddBoolToObject(body, "contentCheckOk", 1);
		cJSON_AddBoolToObject(body, "racyCheckOk", 1);
		ans = innertube("player", VOS_NAME, VOS_ID, VOS_VER, VOS_UA, body);
		cJSON_Delete(body);
		st = str(ans, "playabilityStatus.status");
		r = str(ans, "playabilityStatus.reason");
		/* a bot check: once more with a new visitor id */
		if (attempt || !st || strcmp(st, "LOGIN_REQUIRED") || !r || !strstr(r, "bot"))
			break;
		cJSON_Delete(ans);
	}
	st = str(ans, "playabilityStatus.status");
	if (!st || strcmp(st, "OK")) {
		why = str(ans, "playabilityStatus.reason");
		if (!why)
			why = str(ans, "playabilityStatus.messages.0");
		fail("%s", why ? why : st ? st : "This video is not available");
	}
	return ans;
}

/*
 * Video: H.264 that the decoder takes, the largest whose shorter side
 * is at most @q. Audio: AAC-LC (140) over HE-AAC (139), by bit rate.
 */
static void pick_streams(cJSON *ans, int q, cJSON **best_v_out, cJSON **best_a_out, int *best_p_out)
{
	cJSON *f, *best_v = NULL, *best_a = NULL;
	int best_p = 0, best_ab = 0;

	cJSON_ArrayForEach(f, get(ans, "streamingData.adaptiveFormats")) {
		const char *mime = str(f, "mimeType"), *url = str(f, "url");
		int w = cJSON_GetNumberValue(get(f, "width"));
		int h = cJSON_GetNumberValue(get(f, "height"));
		int br = cJSON_GetNumberValue(get(f, "bitrate"));

		if (!mime || !url)	/* (signatureCipher: not for this client) */
			continue;
		if (!strncmp(mime, "video/mp4", 9) && strstr(mime, "avc1")) {
			int p = w < h ? w : h;

			if (w <= 0 || h <= 0 || sz16(w) > DEC_MAX_W || sz16(h) > DEC_MAX_H || p > q)
				continue;
			if (p > best_p) {
				best_p = p;
				best_v = f;
			}
		} else if (!strncmp(mime, "audio/mp4", 9) && strstr(mime, "mp4a")) {
			int score = br + (strstr(mime, "mp4a.40.2") ? 10000000 : 0);

			if (!best_a || score > best_ab) {
				best_ab = score;
				best_a = f;
			}
		}
	}
	*best_v_out = best_v;
	*best_a_out = best_a;
	if (best_p_out)
		*best_p_out = best_p;
}

static int cmd_video(const char *id, int q, bool audio_only)
{
	cJSON *ans, *best_v = NULL, *best_a = NULL;
	const char *hls;
	char views[32], len[16];
	char *desc;

	ans = player_fetch(id);
	snprintf(views, sizeof(views), "%s", str(ans, "videoDetails.viewCount") ?: "");
	snprintf(len, sizeof(len), "%s", str(ans, "videoDetails.lengthSeconds") ?: "0");
	put("I", 5, str(ans, "videoDetails.title"), str(ans, "videoDetails.author"),
	    views, len, cJSON_IsTrue(get(ans, "videoDetails.isLive")) ? "1" : "0");
	desc = field(str(ans, "videoDetails.shortDescription"), true);
	if (strlen(desc) > 1500)
		strcpy(desc + 1497, "...");
	printf("D\t%s\n", desc);
	free(desc);

	pick_streams(ans, q, &best_v, &best_a, NULL);
	hls = str(ans, "streamingData.hlsManifestUrl");
	if (!best_a || (!audio_only && !best_v)) {
		if (hls) {	/* live streams: HLS only (needs GStreamer's hls plug-in) */
			put("H", 1, hls);
			cJSON_Delete(ans);
			return 0;
		}
		fail("No stream this iPod can play");
	}
	for (int i = 0; i < 2; i++) {
		cJSON *s = i ? best_a : best_v;
		const char *url, *cl;

		if (!s || (!i && audio_only))
			continue;
		url = str(s, "url");
		cl = str(s, "contentLength");
		if (cl && atoll(cl) > 0)
			printf("%s\t%s&range=0-%lld\n", i ? "A" : "U", url, atoll(cl) - 1);
		else
			printf("%s\t%s\n", i ? "A" : "U", url);
		if (!i) {
			printf("S\t%dx%d\n", (int)cJSON_GetNumberValue(get(s, "width")),
			       (int)cJSON_GetNumberValue(get(s, "height")));
		}
	}
	cJSON_Delete(ans);
	return 0;
}

/* ------------------------------------------------------------ thumbnails */

static const char *cache_dir(void)
{
	const char *d = getenv("N72_YT_CACHE");

	return d && *d ? d : "/tmp/n72-yt";
}

/*
 * JPEG @j to @w x @h RGB565 in @path: the middle of the picture at the
 * target's aspect, decoded at the smallest DCT scale that still covers
 * the target (a quarter of the work at 1/2), then box-averaged down.
 */
static bool thumb_write(const unsigned char *j, size_t jn, int w, int h, const char *path)
{
	tjhandle t = tjInitDecompress();
	int jw, jh, ss, cs, nsf, i, dw = 0, dh = 0;
	tjscalingfactor *sf = tjGetScalingFactors(&nsf), best = { 1, 1 };
	unsigned char *rgb = NULL;
	uint16_t *out = NULL;
	bool ok = false;
	char tmp[512];
	FILE *fp;

	if (!t || tjDecompressHeader3(t, j, jn, &jw, &jh, &ss, &cs))
		goto done;
	/* the smallest scale whose picture still covers w x h after the crop */
	for (i = 0; i < nsf; i++) {
		int sw = TJSCALED(jw, sf[i]), sh = TJSCALED(jh, sf[i]);
		int cw = sw, ch = sw * h / w;

		if (ch > sh)
			ch = sh, cw = sh * w / h;
		if (cw >= w && ch >= h && (!dw || sw < dw)) {
			best = sf[i];
			dw = sw;
			dh = sh;
		}
	}
	if (!dw) {
		dw = jw;
		dh = jh;
	}
	rgb = malloc((size_t)dw * dh * 3);
	out = malloc((size_t)w * h * 2);
	if (!rgb || !out ||
	    tjDecompress2(t, j, jn, rgb, dw, 0, dh, TJPF_RGB, TJFLAG_FASTDCT))
		goto done;
	(void)best;
	{
		/* crop to the target aspect, centred */
		int cw = dw, ch = dw * h / w, x0, y0;

		if (ch > dh)
			ch = dh, cw = dh * w / h;
		x0 = (dw - cw) / 2;
		y0 = (dh - ch) / 2;
		for (int y = 0; y < h; y++) {
			int sy0 = y0 + y * ch / h, sy1 = y0 + (y + 1) * ch / h;

			if (sy1 <= sy0)
				sy1 = sy0 + 1;
			for (int x = 0; x < w; x++) {
				int sx0 = x0 + x * cw / w, sx1 = x0 + (x + 1) * cw / w;
				unsigned r = 0, g = 0, b = 0, n = 0;

				if (sx1 <= sx0)
					sx1 = sx0 + 1;
				for (int yy = sy0; yy < sy1; yy++) {
					const unsigned char *p = rgb + ((size_t)yy * dw + sx0) * 3;

					for (int xx = sx0; xx < sx1; xx++, p += 3) {
						r += p[0];
						g += p[1];
						b += p[2];
						n++;
					}
				}
				r /= n;
				g /= n;
				b /= n;
				out[y * w + x] = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
			}
		}
	}
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	fp = fopen(tmp, "wb");
	if (!fp)
		goto done;
	ok = fwrite(out, 2, (size_t)w * h, fp) == (size_t)w * h;
	ok = !fclose(fp) && ok && !rename(tmp, path);
	if (!ok)
		unlink(tmp);
done:
	free(rgb);
	free(out);
	if (t)
		tjDestroy(t);
	return ok;
}

#define THUMB_PAR	6

struct th {
	const char *id;
	char path[512];
	struct buf b;
	CURL *c;
};

static int cmd_thumbs(int w, int h, int n, char **ids)
{
	struct th *v = calloc(n, sizeof(*v));
	int next = 0, running = 0;
	const char *dir = cache_dir();
	CURLM *m = curl_multi_init();
	CURLMsg *msg;
	int left;

	if (!v || !m || w < 8 || h < 8 || w > 640 || h > 480)
		fail("Bad thumbnail request");
	mkdir(dir, 0755);
	for (;;) {
		/* keep THUMB_PAR downloads going */
		while (running < THUMB_PAR && next < n) {
			struct th *t = &v[next++];
			char url[160];
			struct stat st;

			t->id = ids[next - 1];
			if (strlen(t->id) > 32 || strchr(t->id, '/') || strchr(t->id, '.'))
				continue;
			snprintf(t->path, sizeof(t->path), "%s/%s-%dx%d.565", dir, t->id, w, h);
			if (!stat(t->path, &st) && st.st_size == (off_t)w * h * 2) {
				printf("T\t%s\n", t->id);
				continue;
			}
			/* mqdefault: 320x180, already 16:9 (default.jpg is 4:3, letterboxed) */
			snprintf(url, sizeof(url), "https://i.ytimg.com/vi/%s/%s.jpg", t->id,
				 w > 320 || h > 180 ? "hqdefault" : "mqdefault");
			t->c = easy(url, MWEB_UA, &t->b);
			curl_easy_setopt(t->c, CURLOPT_PRIVATE, t);
			/* one HTTP/2 connection for all (one TLS handshake, not six) */
			curl_easy_setopt(t->c, CURLOPT_PIPEWAIT, 1L);
			curl_multi_add_handle(m, t->c);
			running++;
		}
		if (!running)
			break;
		curl_multi_perform(m, &left);
		while ((msg = curl_multi_info_read(m, &left))) {
			struct th *t;
			long code = 0;

			if (msg->msg != CURLMSG_DONE)
				continue;
			curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, (char **)&t);
			curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &code);
			if (msg->data.result == CURLE_OK && code == 200 && t->b.n &&
			    thumb_write((unsigned char *)t->b.p, t->b.n, w, h, t->path)) {
				printf("T\t%s\n", t->id);
				fflush(stdout);
			}
			curl_multi_remove_handle(m, t->c);
			curl_easy_cleanup(t->c);
			t->c = NULL;
			free(t->b.p);
			t->b.p = NULL;
			running--;
		}
		if (running)
			curl_multi_poll(m, NULL, 0, 500, NULL);
	}
	curl_multi_cleanup(m);
	free(v);
	return 0;
}

/* ------------------------------------------------------------ download */

static volatile sig_atomic_t dl_abort;

static void on_dl_sig(int sig)
{
	(void)sig;
	dl_abort = 1;
}

struct dl_prog {
	long long base_done;
	long long total;
	long long last_ms;
};

static long long mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int dl_xfer_cb(void *ud, curl_off_t dlt, curl_off_t dln, curl_off_t ult, curl_off_t uln)
{
	struct dl_prog *p = ud;
	long long now, done, tot;
	int pct;

	(void)ult;
	(void)uln;
	if (dl_abort)
		return 1;
	done = p->base_done + (long long)dln;
	tot = p->total > 0 ? p->total : (p->base_done + (long long)dlt);
	now = mono_ms();
	if (now - p->last_ms < 250 && !(dlt > 0 && dln == dlt))
		return 0;
	p->last_ms = now;
	pct = tot > 0 ? (int)(done * 100LL / tot) : 0;
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	printf("P\t%d\t%lld\t%lld\n", pct, done, tot);
	fflush(stdout);
	return 0;
}

static size_t file_write(char *d, size_t sz, size_t nm, void *ud)
{
	return dl_abort ? 0 : fwrite(d, sz, nm, (FILE *)ud);
}

static bool dl_stream(const char *url, long long cl, const char *part_path,
		      struct dl_prog *prog, long long *got_out)
{
	long long orig_base = prog->base_done;
	long long resume_off = 0;
	struct stat st;

	if (cl > 0 && !stat(part_path, &st) && st.st_size > 0 && st.st_size < cl)
		resume_off = (long long)st.st_size;
	for (int attempt = 0; attempt < 2; attempt++) {
		char *full_url = NULL;
		FILE *fp;
		CURL *c;
		CURLcode r;
		long code = 0;

		if (cl > 0) {
			size_t ulen = strlen(url) + 64;

			full_url = malloc(ulen);
			if (!full_url)
				return false;
			snprintf(full_url, ulen, "%s&range=%lld-%lld", url, resume_off, cl - 1);
		}
		fp = fopen(part_path, resume_off > 0 ? "ab" : "wb");
		if (!fp) {
			free(full_url);
			return false;
		}
		setvbuf(fp, NULL, _IOFBF, 65536);
		prog->base_done = orig_base + resume_off;
		c = easy(full_url ? full_url : url, VOS_UA, NULL);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, fp);
		curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_xfer_cb);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, prog);
		r = curl_easy_perform(c);
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		curl_easy_cleanup(c);
		free(full_url);
		if (fflush(fp) || fclose(fp)) {
			if (dl_abort)
				unlink(part_path);
			prog->base_done = orig_base;
			return false;
		}
		if (!dl_abort && r == CURLE_OK && (code == 200 || code == 206)) {
			if (!stat(part_path, &st)) {
				*got_out = (long long)st.st_size;
				prog->base_done = orig_base + (long long)st.st_size;
				return true;
			}
			prog->base_done = orig_base;
			return false;
		}
		if (dl_abort) {
			unlink(part_path);
			prog->base_done = orig_base;
			return false;
		}
		if (resume_off > 0 && attempt == 0) {
			unlink(part_path);
			resume_off = 0;
			prog->base_done = orig_base;
			continue;
		}
		prog->base_done = orig_base;
		return false;
	}
	return false;
}

static void dl_thumbs(const char *id, const char *dir)
{
	static const int sizes[][2] = { { 112, 63 }, { 288, 162 }, { 217, 122 } };
	char url[160], path[512];
	struct buf b = { 0 };
	long code = 0;
	CURL *c;
	CURLcode r;

	snprintf(url, sizeof(url), "https://i.ytimg.com/vi/%s/mqdefault.jpg", id);
	c = easy(url, MWEB_UA, &b);
	r = curl_easy_perform(c);
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(c);
	if (r == CURLE_OK && code == 200 && b.n > 0) {
		for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			snprintf(path, sizeof(path), "%s/%dx%d.565", dir, sizes[i][0], sizes[i][1]);
			thumb_write((unsigned char *)b.p, b.n, sizes[i][0], sizes[i][1], path);
		}
	}
	free(b.p);
}

static void dl_write_desc(const char *dir, const char *raw)
{
	char path[512], tmp[520];
	size_t n;
	FILE *fp;

	if (!raw)
		raw = "";
	n = strlen(raw);
	if (n > 4096)
		n = 4096;
	snprintf(path, sizeof(path), "%s/desc.txt", dir);
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	fp = fopen(tmp, "wb");
	if (!fp)
		return;
	fwrite(raw, 1, n, fp);
	if (!fclose(fp))
		rename(tmp, path);
	else
		unlink(tmp);
}

static int cmd_download(const char *id, const char *dir, int q, bool audio_only)
{
	struct sigaction sa = { 0 };
	cJSON *ans, *best_v = NULL, *best_a = NULL;
	int best_p = 0;
	long long a_cl = 0, v_cl = 0, got = 0, total_disk = 0;
	struct dl_prog prog = { 0 };
	struct statvfs sv;
	struct stat st;
	char ap[512], apart[520], vp[512], vpart[520], tp[512];
	char views[32], len[16], mode[16];
	const char *a_url, *v_url = NULL, *cl;

	if (!vid_id_ok(id) || !dir || !dir[0])
		fail("Bad download request");
	sa.sa_handler = on_dl_sig;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	mkdir(dir, 0755);

	ans = player_fetch(id);
	if (cJSON_IsTrue(get(ans, "videoDetails.isLive"))) {
		cJSON_Delete(ans);
		fail("Live streams cannot be downloaded");
	}
	pick_streams(ans, q, &best_v, &best_a, &best_p);
	if (!best_a || (!audio_only && !best_v)) {
		cJSON_Delete(ans);
		fail("No stream this iPod can play");
	}
	snprintf(views, sizeof(views), "%s", str(ans, "videoDetails.viewCount") ?: "");
	snprintf(len, sizeof(len), "%s", str(ans, "videoDetails.lengthSeconds") ?: "0");
	put("I", 5, str(ans, "videoDetails.title"), str(ans, "videoDetails.author"),
	    views, len, "0");
	fflush(stdout);
	dl_write_desc(dir, str(ans, "videoDetails.shortDescription"));

	a_url = str(best_a, "url");
	cl = str(best_a, "contentLength");
	if (cl)
		a_cl = atoll(cl);
	if (!audio_only) {
		v_url = str(best_v, "url");
		cl = str(best_v, "contentLength");
		if (cl)
			v_cl = atoll(cl);
	}
	if (!statvfs(dir, &sv) && a_cl + v_cl > 0) {
		unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_frsize;
		unsigned long long need = (unsigned long long)(a_cl + v_cl) + 32ULL * 1024 * 1024;

		if (avail < need) {
			cJSON_Delete(ans);
			fail("Not enough free space (%llu MB free)", avail / (1024ULL * 1024));
		}
	}

	prog.total = a_cl + v_cl;
	snprintf(ap, sizeof(ap), "%s/audio.m4a", dir);
	snprintf(apart, sizeof(apart), "%s.part", ap);
	snprintf(vp, sizeof(vp), "%s/video.mp4", dir);
	snprintf(vpart, sizeof(vpart), "%s.part", vp);

	if (!dl_stream(a_url, a_cl, apart, &prog, &got) ||
	    (!audio_only && !dl_stream(v_url, v_cl, vpart, &prog, &got))) {
		unlink(apart);
		unlink(vpart);
		cJSON_Delete(ans);
		fail(dl_abort ? "Download canceled" : "Download failed");
	}
	if (dl_abort) {
		unlink(apart);
		unlink(vpart);
		cJSON_Delete(ans);
		fail("Download canceled");
	}
	dl_thumbs(id, dir);
	if (rename(apart, ap) || (!audio_only && rename(vpart, vp))) {
		unlink(apart);
		unlink(vpart);
		cJSON_Delete(ans);
		fail("Could not save downloaded file");
	}
	if (!stat(ap, &st))
		total_disk += (long long)st.st_size;
	if (!audio_only && !stat(vp, &st))
		total_disk += (long long)st.st_size;
	{
		static const char *const extra[] = {
			"desc.txt", "112x63.565", "288x162.565", "217x122.565"
		};

		for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
			snprintf(tp, sizeof(tp), "%s/%s", dir, extra[i]);
			if (!stat(tp, &st))
				total_disk += (long long)st.st_size;
		}
	}
	if (audio_only)
		snprintf(mode, sizeof(mode), "audio");
	else
		snprintf(mode, sizeof(mode), "%dp", best_p > 0 ? best_p : q);
	printf("O\t%s\t%s\t%lld\n", id, mode, total_disk);
	fflush(stdout);
	cJSON_Delete(ans);
	return 0;
}

/* ------------------------------------------------------------ main */

static int usage(void)
{
	fprintf(stderr,
		"usage: n72-yt search QUERY\n"
		"       n72-yt more TOKEN\n"
		"       n72-yt video ID [-q 240|360] [-a]\n"
		"       n72-yt download ID -o DIR [-q 240|360] [-a]\n"
		"       n72-yt thumbs W H ID...\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *e;
	int r;

	setvbuf(stdout, NULL, _IOLBF, 0);
	utf8_out = (e = getenv("N72_YT_UTF8")) && *e == '1';
	if ((e = getenv("N72_YT_HL")) && *e)
		hl = e;
	if ((e = getenv("N72_YT_REGION")) && *e)
		gl = e;
	if (argc < 3)
		return usage();
	curl_global_init(CURL_GLOBAL_DEFAULT);
	if (!strcmp(argv[1], "search")) {
		r = cmd_search(argv[2], NULL);
	} else if (!strcmp(argv[1], "more")) {
		r = cmd_search(NULL, argv[2]);
	} else if (!strcmp(argv[1], "video")) {
		int q = 360, opt;
		bool a = false;

		optind = 3;
		while ((opt = getopt(argc, argv, "q:a")) != -1) {
			if (opt == 'q')
				q = atoi(optarg);
			else if (opt == 'a')
				a = true;
			else
				return usage();
		}
		if (q < 144)
			q = 144;
		r = cmd_video(argv[2], q, a);
	} else if (!strcmp(argv[1], "download")) {
		int q = 360, opt;
		bool a = false;
		const char *dir = NULL;

		optind = 3;
		while ((opt = getopt(argc, argv, "q:ao:")) != -1) {
			if (opt == 'q')
				q = atoi(optarg);
			else if (opt == 'a')
				a = true;
			else if (opt == 'o')
				dir = optarg;
			else
				return usage();
		}
		if (!dir || !*dir)
			return usage();
		if (q < 144)
			q = 144;
		r = cmd_download(argv[2], dir, q, a);
	} else if (!strcmp(argv[1], "thumbs") && argc >= 5) {
		r = cmd_thumbs(atoi(argv[2]), atoi(argv[3]), argc - 4, argv + 4);
	} else {
		return usage();
	}
	curl_global_cleanup();
	return r;
}
