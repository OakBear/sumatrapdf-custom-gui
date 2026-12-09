/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3

   PptxToPdf: renders a .pptx presentation as a fixed-layout PDF (one page per
   slide), so that it reads like a PDF: page-by-page navigation, zoom, text
   selection, search, printing and full-screen show.

   M0 scope: slide size and order, backgrounds, shapes (rect/roundRect/ellipse/
   line), solid fills, two-stop gradients approximated by their average, solid
   outlines, text bodies (runs with size/bold/italic/underline/colour/theme
   fonts, paragraph alignment, bullets, insets, vertical anchor, normAutofit),
   pictures with srcRect cropping, groups. Unsupported constructs are skipped
   shape-by-shape: a bad shape never aborts the document.

   Included by local/EngineMupdf.cpp after base/Base.h and mupdf/fitz.h. */
#pragma once

#include "mupdf/fitz.h"
#include "mupdf/pdf.h"

namespace pptxfix {

static const float kEmuToPt = 1.0f / 12700.0f;

struct Rgb {
    float r = 0, g = 0, b = 0;
};

struct ThemeColor {
    char name[24];
    Rgb c;
};

struct Theme {
    Vec<ThemeColor> colors;
    char* majorLatin = nullptr;
    char* minorLatin = nullptr;
    char* majorEa = nullptr;
    char* minorEa = nullptr;

    void Free(fz_context* ctx);
    bool Find(const char* name, Rgb* out) const;
};

static float ClampF(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool ParseHexRgb(const char* s, Rgb* out) {
    if (!s || !s[0]) return false;
    int v[6];
    int n = 0;
    for (int i = 0; s[i] && n < 6; i++) {
        int d = HexNibble(s[i]);
        if (d < 0) break;
        v[n++] = d;
    }
    if (n < 6) return false;
    out->r = (float)((v[0] << 4) | v[1]) / 255.0f;
    out->g = (float)((v[2] << 4) | v[3]) / 255.0f;
    out->b = (float)((v[4] << 4) | v[5]) / 255.0f;
    return true;
}

static void RgbToHsl(Rgb in, float* h, float* s, float* l) {
    float mx = in.r > in.g ? (in.r > in.b ? in.r : in.b) : (in.g > in.b ? in.g : in.b);
    float mn = in.r < in.g ? (in.r < in.b ? in.r : in.b) : (in.g < in.b ? in.g : in.b);
    *l = (mx + mn) * 0.5f;
    if (mx == mn) {
        *h = 0;
        *s = 0;
        return;
    }
    float d = mx - mn;
    *s = *l > 0.5f ? d / (2.0f - mx - mn) : d / (mx + mn);
    if (mx == in.r) {
        *h = (in.g - in.b) / d + (in.g < in.b ? 6.0f : 0.0f);
    } else if (mx == in.g) {
        *h = (in.b - in.r) / d + 2.0f;
    } else {
        *h = (in.r - in.g) / d + 4.0f;
    }
    *h /= 6.0f;
}

static float HueToRgb(float p, float q, float t) {
    if (t < 0) t += 1.0f;
    if (t > 1) t -= 1.0f;
    if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
    if (t < 0.5f) return q;
    if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
    return p;
}

static Rgb HslToRgb(float h, float s, float l) {
    Rgb out;
    if (s <= 0) {
        out.r = out.g = out.b = l;
        return out;
    }
    float q = l < 0.5f ? l * (1.0f + s) : l + s - l * s;
    float p = 2.0f * l - q;
    out.r = HueToRgb(p, q, h + 1.0f / 3.0f);
    out.g = HueToRgb(p, q, h);
    out.b = HueToRgb(p, q, h - 1.0f / 3.0f);
    return out;
}

void Theme::Free(fz_context* ctx) {
    VecClear(colors);
    fz_free(ctx, majorLatin);
    fz_free(ctx, minorLatin);
    fz_free(ctx, majorEa);
    fz_free(ctx, minorEa);
    majorLatin = minorLatin = majorEa = minorEa = nullptr;
}

bool Theme::Find(const char* name, Rgb* out) const {
    if (!name) return false;
    for (int i = 0; i < len(colors); i++) {
        if (str::EqI(Str(colors[i].name), Str(name))) {
            *out = colors[i].c;
            return true;
        }
    }
    const char* alias = nullptr;
    if (str::EqI(Str(name), StrL("bg1")) || str::EqI(Str(name), StrL("lt1"))) alias = "lt1";
    else if (str::EqI(Str(name), StrL("tx1")) || str::EqI(Str(name), StrL("dk1"))) alias = "dk1";
    else if (str::EqI(Str(name), StrL("bg2")) || str::EqI(Str(name), StrL("lt2"))) alias = "lt2";
    else if (str::EqI(Str(name), StrL("tx2")) || str::EqI(Str(name), StrL("dk2"))) alias = "dk2";
    if (alias) {
        for (int i = 0; i < len(colors); i++) {
            if (str::EqI(Str(colors[i].name), Str(alias))) {
                *out = colors[i].c;
                return true;
            }
        }
    }
    return false;
}

//--- package helpers --------------------------------------------------------

static const char* XAtt(fz_xml* n, const char* a) {
    return n ? fz_xml_att(n, a) : nullptr;
}

static bool XAttIs(fz_xml* n, const char* a, const char* v) {
    const char* s = XAtt(n, a);
    return s && v && strcmp(s, v) == 0;
}

static float XAttF(fz_xml* n, const char* a, float def) {
    const char* s = XAtt(n, a);
    if (!s || !s[0]) return def;
    return (float)atof(s);
}

static int XAttI(fz_xml* n, const char* a, int def) {
    const char* s = XAtt(n, a);
    if (!s || !s[0]) return def;
    return (int)atof(s);
}

static fz_xml* Child(fz_xml* n, const char* tag) {
    return n ? fz_xml_find_down(n, tag) : nullptr;
}

// "ppt/slides/slide1.xml" -> "ppt/slides/_rels/slide1.xml.rels"
static void MakeRelsName(const char* part, char* out, int outLen) {
    const char* slash = strrchr(part, '/');
    if (!slash) {
        snprintf(out, outLen, "_rels/%s.rels", part);
        return;
    }
    int dirLen = (int)(slash - part) + 1;
    snprintf(out, outLen, "%.*s_rels/%s.rels", dirLen, part, slash + 1);
}

static void DirOf(const char* part, char* out, int outLen) {
    const char* slash = strrchr(part, '/');
    if (!slash) {
        out[0] = 0;
        return;
    }
    snprintf(out, outLen, "%.*s", (int)(slash - part) + 1, part);
}

// joins dir + target and normalizes "." / ".." segments
static void JoinAndNormalize(const char* dir, const char* target, char* out, int outLen) {
    char tmp[1024];
    if (target[0] == '/') {
        snprintf(tmp, (int)sizeof(tmp), "%s", target + 1);
    } else {
        snprintf(tmp, (int)sizeof(tmp), "%s%s", dir, target);
    }
    char buf[1024];
    snprintf(buf, (int)sizeof(buf), "%s", tmp);
    char* segs[128];
    int nSegs = 0;
    char* p = buf;
    while (p && *p && nSegs < 128) {
        char* slash = strchr(p, '/');
        if (slash) *slash = 0;
        if (p[0] == 0 || (p[0] == '.' && p[1] == 0)) {
            // skip
        } else if (p[0] == '.' && p[1] == '.' && p[2] == 0) {
            if (nSegs > 0) nSegs--;
        } else {
            segs[nSegs++] = p;
        }
        p = slash ? slash + 1 : nullptr;
    }
    int used = 0;
    out[0] = 0;
    for (int i = 0; i < nSegs && used < outLen; i++) {
        used += snprintf(out + used, outLen - used, "%s%s", i ? "/" : "", segs[i]);
    }
}

// reads a package part; nullptr when it is missing or unreadable
static fz_buffer* ReadEntry(fz_context* ctx, fz_archive* zip, const char* part) {
    if (!part || !part[0]) return nullptr;
    if (!fz_has_archive_entry(ctx, zip, part)) return nullptr;
    fz_buffer* buf = nullptr;
    fz_try(ctx) {
        buf = fz_read_archive_entry(ctx, zip, part);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
        buf = nullptr;
    }
    return buf;
}

// part name of relationship id, fz_free'd by caller; nullptr when absent
static char* RelTargetById(fz_context* ctx, fz_archive* zip, const char* part, const char* id) {
    if (!id || !id[0]) return nullptr;
    char relsName[512];
    MakeRelsName(part, relsName, (int)sizeof(relsName));
    fz_buffer* buf = nullptr;
    fz_xml* doc = nullptr;
    char* res = nullptr;
    char dir[512];
    DirOf(part, dir, (int)sizeof(dir));
    fz_try(ctx) {
        buf = ReadEntry(ctx, zip, relsName);
        if (buf) doc = fz_parse_xml(ctx, buf, 0);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
    }
    if (doc) {
        fz_xml* root = fz_xml_root(doc);
        for (fz_xml* r = Child(root, "Relationship"); r; r = fz_xml_find_next(r, "Relationship")) {
            const char* rid = XAtt(r, "Id");
            if (!rid || strcmp(rid, id) != 0) continue;
            const char* target = XAtt(r, "Target");
            if (target) {
                char joined[1024];
                JoinAndNormalize(dir, target, joined, (int)sizeof(joined));
                res = fz_strdup(ctx, joined);
            }
            break;
        }
    }
    fz_drop_xml(ctx, doc);
    fz_drop_buffer(ctx, buf);
    return res;
}

// target of the first relationship whose Type ends with typeSuffix
static char* RelTargetByType(fz_context* ctx, fz_archive* zip, const char* part, const char* typeSuffix) {
    char relsName[512];
    MakeRelsName(part, relsName, (int)sizeof(relsName));
    fz_buffer* buf = nullptr;
    fz_xml* doc = nullptr;
    char* res = nullptr;
    char dir[512];
    DirOf(part, dir, (int)sizeof(dir));
    fz_try(ctx) {
        buf = ReadEntry(ctx, zip, relsName);
        if (buf) doc = fz_parse_xml(ctx, buf, 0);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
    }
    if (doc) {
        fz_xml* root = fz_xml_root(doc);
        for (fz_xml* r = Child(root, "Relationship"); r; r = fz_xml_find_next(r, "Relationship")) {
            const char* type = XAtt(r, "Type");
            const char* target = XAtt(r, "Target");
            if (!type || !target) continue;
            size_t tl = strlen(type), sl = strlen(typeSuffix);
            if (tl < sl || strcmp(type + tl - sl, typeSuffix) != 0) continue;
            char joined[1024];
            JoinAndNormalize(dir, target, joined, (int)sizeof(joined));
            res = fz_strdup(ctx, joined);
            break;
        }
    }
    fz_drop_xml(ctx, doc);
    fz_drop_buffer(ctx, buf);
    return res;
}

static fz_xml* LoadPartXml(fz_context* ctx, fz_archive* zip, const char* part) {
    if (!part || !part[0]) return nullptr;
    fz_buffer* buf = nullptr;
    fz_xml* doc = nullptr;
    fz_try(ctx) {
        buf = ReadEntry(ctx, zip, part);
        if (buf) doc = fz_parse_xml(ctx, buf, 0);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
        doc = nullptr;
    }
    fz_drop_buffer(ctx, buf);
    return doc;
}

//--- colours -----------------------------------------------------------------

static void ApplyColorModifiers(fz_xml* clr, Rgb* c) {
    for (fz_xml* m = fz_xml_down(clr); m; m = fz_xml_next(m)) {
        const char* tag = fz_xml_tag(m);
        if (!tag) continue;
        float val = XAttF(m, "val", 100000.0f) / 100000.0f;
        float h, s, l;
        if (strcmp(tag, "lumMod") == 0) {
            RgbToHsl(*c, &h, &s, &l);
            *c = HslToRgb(h, s, ClampF(l * val, 0, 1));
        } else if (strcmp(tag, "lumOff") == 0) {
            RgbToHsl(*c, &h, &s, &l);
            *c = HslToRgb(h, s, ClampF(l + val, 0, 1));
        } else if (strcmp(tag, "tint") == 0) {
            c->r = c->r * val + (1.0f - val);
            c->g = c->g * val + (1.0f - val);
            c->b = c->b * val + (1.0f - val);
        } else if (strcmp(tag, "shade") == 0) {
            c->r *= val;
            c->g *= val;
            c->b *= val;
        }
    }
}

static const char* kPrstColors[][2] = {
    {"black", "000000"}, {"white", "FFFFFF"},   {"red", "FF0000"},   {"green", "008000"}, {"blue", "0000FF"},
    {"yellow", "FFFF00"}, {"gray", "808080"},   {"grey", "808080"},  {"darkGray", "A9A9A9"}, {"lightGray", "D3D3D3"},
    {"orange", "FFA500"}, {"purple", "800080"}, {"cyan", "00FFFF"},  {"magenta", "FF00FF"},
};

// <a:srgbClr> <a:schemeClr> <a:prstClr> <a:sysClr>
static bool ParseColorEl(fz_xml* clr, const Theme* th, Rgb* out, float* alpha) {
    if (!clr) return false;
    const char* tag = fz_xml_tag(clr);
    if (!tag) return false;
    bool ok = false;
    if (strcmp(tag, "srgbClr") == 0) {
        ok = ParseHexRgb(XAtt(clr, "val"), out);
    } else if (strcmp(tag, "schemeClr") == 0) {
        const char* v = XAtt(clr, "val");
        if (v && strcmp(v, "phClr") == 0) {
            out->r = out->g = out->b = 0;
            ok = true;
        } else if (th) {
            ok = th->Find(v, out);
        }
    } else if (strcmp(tag, "prstClr") == 0) {
        const char* v = XAtt(clr, "val");
        for (size_t i = 0; i < sizeof(kPrstColors) / sizeof(kPrstColors[0]); i++) {
            if (v && strcmp(v, kPrstColors[i][0]) == 0) {
                ok = ParseHexRgb(kPrstColors[i][1], out);
                break;
            }
        }
    } else if (strcmp(tag, "sysClr") == 0) {
        ok = ParseHexRgb(XAtt(clr, "lastClr"), out);
    }
    if (!ok) return false;
    ApplyColorModifiers(clr, out);
    for (fz_xml* m = fz_xml_down(clr); m; m = fz_xml_next(m)) {
        const char* t = fz_xml_tag(m);
        if (t && strcmp(t, "alpha") == 0) *alpha = XAttF(m, "val", 100000.0f) / 100000.0f;
    }
    return true;
}

static bool ParseSolidFill(fz_xml* fill, const Theme* th, Rgb* out, float* alpha) {
    if (!fill) return false;
    for (fz_xml* c = fz_xml_down(fill); c; c = fz_xml_next(c)) {
        if (ParseColorEl(c, th, out, alpha)) return true;
    }
    return false;
}

//--- theme -------------------------------------------------------------------

static void ParseTheme(fz_context* ctx, fz_xml* doc, Theme* th) {
    if (!doc) return;
    fz_xml* root = fz_xml_root(doc);
    fz_xml* scheme = fz_xml_find_dfs(root, "clrScheme", nullptr, nullptr);
    if (scheme) {
        for (fz_xml* slot = fz_xml_down(scheme); slot; slot = fz_xml_next(slot)) {
            const char* name = fz_xml_tag(slot);
            if (!name) continue;
            Rgb c;
            float alpha = 1;
            bool ok = false;
            for (fz_xml* ce = fz_xml_down(slot); ce; ce = fz_xml_next(ce)) {
                ok = ParseColorEl(ce, nullptr, &c, &alpha);
                if (ok) break;
            }
            if (!ok) continue;
            if (len(th->colors) >= 32) break;
            ThemeColor tc;
            snprintf(tc.name, (int)sizeof(tc.name), "%s", name);
            tc.c = c;
            VecAppend(th->colors, tc);
        }
    }
    fz_xml* fontScheme = fz_xml_find_dfs(root, "fontScheme", nullptr, nullptr);
    if (fontScheme) {
        for (fz_xml* grp = fz_xml_down(fontScheme); grp; grp = fz_xml_next(grp)) {
            const char* gtag = fz_xml_tag(grp);
            bool major = gtag && strcmp(gtag, "majorFont") == 0;
            bool minor = gtag && strcmp(gtag, "minorFont") == 0;
            if (!major && !minor) continue;
            fz_xml* latin = fz_xml_find_down(grp, "latin");
            fz_xml* ea = fz_xml_find_down(grp, "ea");
            const char* latinName = XAtt(latin, "typeface");
            const char* eaName = XAtt(ea, "typeface");
            if (major) {
                if (latinName && latinName[0]) th->majorLatin = fz_strdup(ctx, latinName);
                if (eaName && eaName[0]) th->majorEa = fz_strdup(ctx, eaName);
            } else {
                if (latinName && latinName[0]) th->minorLatin = fz_strdup(ctx, latinName);
                if (eaName && eaName[0]) th->minorEa = fz_strdup(ctx, eaName);
            }
        }
    }
}

//--- transforms --------------------------------------------------------------

// maps child coordinates of one group level onto the page (points)
struct Xf {
    float sx = 1, sy = 1, tx = 0, ty = 0;

    fz_rect Apply(fz_rect r) const {
        return fz_make_rect(tx + r.x0 * sx, ty + r.y0 * sy, tx + r.x1 * sx, ty + r.y1 * sy);
    }
};

static Xf XfCombine(const Xf& outer, const Xf& inner) {
    Xf r;
    r.sx = outer.sx * inner.sx;
    r.sy = outer.sy * inner.sy;
    r.tx = outer.tx + inner.tx * outer.sx;
    r.ty = outer.ty + inner.ty * outer.sy;
    return r;
}

//--- fill / line -------------------------------------------------------------

struct FillSpec {
    int kind = 0; // 0 = none, 1 = solid, 2 = gradient (approximated)
    Rgb c0{}, c1{};
    float a0 = 1, a1 = 1;
};

struct LineSpec {
    bool has = false;
    float w = 1;
    Rgb c{};
    float a = 1;
};

static FillSpec ParseFillSpec(fz_xml* spPr, const Theme* th) {
    FillSpec f;
    if (!spPr) return f;
    if (fz_xml_find_down(spPr, "noFill")) return f;
    fz_xml* solid = fz_xml_find_down(spPr, "solidFill");
    if (solid) {
        if (ParseSolidFill(solid, th, &f.c0, &f.a0)) {
            f.kind = 1;
            f.c1 = f.c0;
            f.a1 = f.a0;
        }
        return f;
    }
    fz_xml* grad = fz_xml_find_down(spPr, "gradFill");
    if (grad) {
        // M0: blend the first and the last stop into one average colour
        fz_xml* lst = fz_xml_find_down(grad, "gsLst");
        Rgb first{}, last{};
        float fa = 1, la = 1;
        bool haveFirst = false, haveLast = false;
        for (fz_xml* gs = Child(lst, "gs"); gs; gs = fz_xml_find_next(gs, "gs")) {
            Rgb c;
            float al = 1;
            bool ok = false;
            for (fz_xml* ce = fz_xml_down(gs); ce; ce = fz_xml_next(ce)) {
                ok = ParseColorEl(ce, th, &c, &al);
                if (ok) break;
            }
            if (!ok) continue;
            if (!haveFirst) {
                first = c;
                fa = al;
                haveFirst = true;
            }
            last = c;
            la = al;
            haveLast = true;
        }
        if (haveFirst && haveLast) {
            f.kind = 2;
            f.c0 = first;
            f.c1 = last;
            f.a0 = fa;
            f.a1 = la;
        }
        return f;
    }
    return f;
}

static LineSpec ParseLineSpec(fz_xml* spPr, const Theme* th) {
    LineSpec l;
    if (!spPr) return l;
    fz_xml* ln = fz_xml_find_down(spPr, "ln");
    if (!ln) return l;
    if (fz_xml_find_down(ln, "noFill")) return l;
    l.w = XAttF(ln, "w", 9525.0f) * kEmuToPt;
    if (l.w <= 0) l.w = 1;
    fz_xml* solid = fz_xml_find_down(ln, "solidFill");
    if (solid && ParseSolidFill(solid, th, &l.c, &l.a)) {
        l.has = true;
    } else {
        Rgb c;
        if (th && th->Find("tx1", &c)) {
            l.c = c;
            l.has = true;
        }
    }
    return l;
}

//--- fonts -------------------------------------------------------------------

struct FontEnt {
    char* key;
    fz_font* font;
};

struct Renderer {
    fz_context* ctx = nullptr;
    fz_archive* zip = nullptr;
    Theme theme;
    fz_device* dev = nullptr;
    Vec<FontEnt> fonts;
    // inherited text defaults
    float titleSz = 44;
    float bodySz = 18;
    Rgb defColor{};
    float defAlpha = 1;
    char* defLatin = nullptr;
    char* defEa = nullptr;

    fz_font* LoadFont(const char* family, bool bold, bool italic);
    fz_font* ResolveFamily(const char* typeface, bool bold, bool italic);
    void FreeFonts();
};

void Renderer::FreeFonts() {
    for (int i = 0; i < len(fonts); i++) {
        fz_drop_font(ctx, fonts[i].font);
        fz_free(ctx, fonts[i].key);
    }
    VecClear(fonts);
    theme.Free(ctx);
    fz_free(ctx, defLatin);
    fz_free(ctx, defEa);
    defLatin = defEa = nullptr;
}

fz_font* Renderer::LoadFont(const char* family, bool bold, bool italic) {
    // SUMATRA_PPTX_FONT overrides every family with one font file; useful on
    // systems whose font service can't be queried (and for testing), and it is
    // cached under a single key so a large font file is parsed only once
    const char* fontFile = getenv("SUMATRA_PPTX_FONT");
    char key[512];
    if (fontFile && fontFile[0]) {
        snprintf(key, (int)sizeof(key), "file:%s|%d|%d", fontFile, bold ? 1 : 0, italic ? 1 : 0);
    } else {
        snprintf(key, (int)sizeof(key), "%s|%d|%d", family ? family : "", bold ? 1 : 0, italic ? 1 : 0);
    }
    for (int i = 0; i < len(fonts); i++) {
        if (strcmp(fonts[i].key, key) == 0) return fonts[i].font;
    }
    fz_font* f = nullptr;
    if (!fontFile) {
        static const char* kFallbacks[] = {"Arial",     "Helvetica",       "Liberation Sans", "DejaVu Sans",
                                           "Segoe UI",  "Tahoma",          "Verdana",         "Times New Roman",
                                           "Noto Sans", "Microsoft YaHei", "SimSun",          "Noto Sans CJK SC"};
        if (family && family[0]) f = fz_load_system_font(ctx, family, bold ? 1 : 0, italic ? 1 : 0, 0);
        for (size_t i = 0; !f && i < sizeof(kFallbacks) / sizeof(kFallbacks[0]); i++) {
            f = fz_load_system_font(ctx, kFallbacks[i], bold ? 1 : 0, italic ? 1 : 0, 0);
        }
    } else {
        fz_try(ctx) {
            f = fz_new_font_from_file(ctx, "pptx-fallback", fontFile, 0, 0);
        }
        fz_catch(ctx) {
            f = nullptr;
        }
        if (f) fz_set_font_embedding(ctx, f, 1);
    }
    if (!f) return nullptr;
    FontEnt ent;
    ent.key = fz_strdup(ctx, key);
    ent.font = f;
    VecAppend(fonts, ent);
    return f;
}

fz_font* Renderer::ResolveFamily(const char* typeface, bool bold, bool italic) {
    const char* name = typeface;
    if (name && name[0] == '+') {
        if (strcmp(name, "+mj-lt") == 0) name = theme.majorLatin;
        else if (strcmp(name, "+mn-lt") == 0) name = theme.minorLatin;
        else if (strcmp(name, "+mj-ea") == 0) name = theme.majorEa;
        else if (strcmp(name, "+mn-ea") == 0) name = theme.minorEa;
        else name = nullptr;
    }
    if (!name || !name[0]) name = theme.minorLatin;
    if (!name || !name[0]) name = defLatin;
    return LoadFont(name, bold, italic);
}

// CJK and symbol fallbacks: office documents routinely mix scripts in one run
static fz_font* FontForChar(Renderer* r, fz_font* base, int uni, int* gidOut) {
    int gid = base ? fz_encode_character(r->ctx, base, uni) : 0;
    if (gid > 0) {
        *gidOut = gid;
        return base;
    }
    static const char* kCjk[] = {"Microsoft YaHei", "SimSun", "Noto Sans CJK SC", "Source Han Sans SC",
                                 "WenQuanYi Zen Hei", "Arial Unicode MS"};
    for (size_t i = 0; i < sizeof(kCjk) / sizeof(kCjk[0]); i++) {
        fz_font* f = r->LoadFont(kCjk[i], false, false);
        if (!f) continue;
        int g = fz_encode_character(r->ctx, f, uni);
        if (g > 0) {
            *gidOut = g;
            return f;
        }
    }
    *gidOut = gid;
    return base;
}
static float RW(fz_rect r) { return r.x1 - r.x0; }
static float RH(fz_rect r) { return r.y1 - r.y0; }

static void PathRect(fz_context* ctx, fz_path* p, fz_rect r) {
    fz_moveto(ctx, p, r.x0, r.y0);
    fz_lineto(ctx, p, r.x1, r.y0);
    fz_lineto(ctx, p, r.x1, r.y1);
    fz_lineto(ctx, p, r.x0, r.y1);
    fz_closepath(ctx, p);
}

static void PathRoundRect(fz_context* ctx, fz_path* p, fz_rect r, float rad) {
    float w = RW(r), h = RH(r);
    rad = ClampF(rad, 0, w * 0.5f);
    rad = ClampF(rad, 0, h * 0.5f);
    float k = 0.5523f * rad;
    fz_moveto(ctx, p, r.x0 + rad, r.y0);
    fz_lineto(ctx, p, r.x1 - rad, r.y0);
    fz_curveto(ctx, p, r.x1 - rad + k, r.y0, r.x1, r.y0 + rad - k, r.x1, r.y0 + rad);
    fz_lineto(ctx, p, r.x1, r.y1 - rad);
    fz_curveto(ctx, p, r.x1, r.y1 - rad + k, r.x1 - rad + k, r.y1, r.x1 - rad, r.y1);
    fz_lineto(ctx, p, r.x0 + rad, r.y1);
    fz_curveto(ctx, p, r.x0 + rad - k, r.y1, r.x0, r.y1 - rad + k, r.x0, r.y1 - rad);
    fz_lineto(ctx, p, r.x0, r.y0 + rad);
    fz_curveto(ctx, p, r.x0, r.y0 + rad - k, r.x0 + rad - k, r.y0, r.x0 + rad, r.y0);
    fz_closepath(ctx, p);
}

static void PathEllipse(fz_context* ctx, fz_path* p, fz_rect r) {
    float cx = (r.x0 + r.x1) * 0.5f, cy = (r.y0 + r.y1) * 0.5f;
    float rx = RW(r) * 0.5f, ry = RH(r) * 0.5f;
    float kx = rx * 0.5523f, ky = ry * 0.5523f;
    fz_moveto(ctx, p, cx + rx, cy);
    fz_curveto(ctx, p, cx + rx, cy + ky, cx + kx, cy + ry, cx, cy + ry);
    fz_curveto(ctx, p, cx - kx, cy + ry, cx - rx, cy + ky, cx - rx, cy);
    fz_curveto(ctx, p, cx - rx, cy - ky, cx - kx, cy - ry, cx, cy - ry);
    fz_curveto(ctx, p, cx + kx, cy - ry, cx + rx, cy - ky, cx + rx, cy);
    fz_closepath(ctx, p);
}

//--- text --------------------------------------------------------------------

struct Chip {
    int gid = 0;
    int uni = 0;
    fz_font* font = nullptr;
    float adv = 0;   // em units
    float size = 12; // points
    Rgb col{};
    float alpha = 1;
    bool underline = false;
};

struct LineInfo {
    int start = 0;
    int count = 0;
    float width = 0;
    float height = 12;
    float before = 0;
    float after = 0;
    float leftIndent = 0;
    int align = 0;
    bool hasBullet = false;
    int bulletGid = 0;
    fz_font* bulletFont = nullptr;
    Rgb bulletCol{};
    float bulletSize = 12;
};

struct RunDefaults {
    float size = 18;
    Rgb col{};
    float alpha = 1;
    bool bold = false;
    bool italic = false;
    bool underline = false;
    const char* latin = nullptr;
    const char* ea = nullptr;
};

struct ParaProps {
    int align = 0; // 0 left, 1 center, 2 right
    float marL = 0;
    float before = 0;
    float after = 0;
    float lineSpc = 1.2f;
    bool hasBullet = false;
    int bulletGid = 0;
    fz_font* bulletFont = nullptr;
    Rgb bulletCol{};
    float bulletSize = 12;
};

static void ChipsFromText(Renderer* r, const char* text, fz_font* latinFont, fz_font* eaFont, const RunDefaults& def,
                          Vec<Chip>& chips) {
    if (!text) return;
    fz_context* ctx = r->ctx;
    const char* p = text;
    while (*p) {
        int uni = 0;
        int used = fz_chartorune(&uni, p);
        if (used <= 0) break;
        p += used;
        if (uni == '\r' || uni == '\n') uni = ' ';
        fz_font* base = (uni >= 0x2E80) ? (eaFont ? eaFont : latinFont) : latinFont;
        int gid = 0;
        fz_font* font = FontForChar(r, base, uni, &gid);
        Chip c;
        c.gid = gid;
        c.uni = uni;
        c.font = font;
        c.adv = font ? fz_advance_glyph(ctx, font, gid, 0) : 0.5f;
        c.size = def.size;
        c.col = def.col;
        c.alpha = def.alpha;
        c.underline = def.underline;
        VecAppend(chips, c);
    }
}

static void CloseLine(Vec<Chip>& chips, Vec<LineInfo>& lines, int start, int end, const ParaProps& pp,
                      float defaultSz) {
    if (end <= start) return;
    LineInfo li;
    li.start = start;
    li.count = end - start;
    li.align = pp.align;
    li.leftIndent = pp.marL;
    float maxSz = 0, w = 0;
    for (int i = start; i < end; i++) {
        w += chips[i].adv * chips[i].size;
        if (chips[i].size > maxSz) maxSz = chips[i].size;
    }
    li.width = w;
    li.height = (maxSz > 0 ? maxSz : defaultSz) * pp.lineSpc;
    VecAppend(lines, li);
}

static void AppendParagraph(Renderer* r, fz_xml* p, const RunDefaults& def, float availW, const ParaProps& pp,
                            float autoFit, Vec<Chip>& chips, Vec<LineInfo>& lines) {
    fz_context* ctx = r->ctx;
    int paraFirstChip = len(chips);
    for (fz_xml* node = fz_xml_down(p); node; node = fz_xml_next(node)) {
        const char* tag = fz_xml_tag(node);
        if (!tag) continue;
        if (strcmp(tag, "r") == 0 || strcmp(tag, "fld") == 0) {
            RunDefaults rd = def;
            rd.size = def.size * autoFit;
            fz_xml* rPr = fz_xml_find_down(node, "rPr");
            if (rPr) {
                const char* sz = XAtt(rPr, "sz");
                if (sz) rd.size = XAttF(rPr, "sz", def.size * 100) / 100.0f * autoFit;
                const char* b = XAtt(rPr, "b");
                if (b) rd.bold = (strcmp(b, "1") == 0 || strcmp(b, "true") == 0);
                const char* it = XAtt(rPr, "i");
                if (it) rd.italic = (strcmp(it, "1") == 0 || strcmp(it, "true") == 0);
                const char* u = XAtt(rPr, "u");
                if (u && strcmp(u, "none") != 0) rd.underline = true;
                fz_xml* solid = fz_xml_find_down(rPr, "solidFill");
                if (solid) ParseSolidFill(solid, &r->theme, &rd.col, &rd.alpha);
                fz_xml* latin = fz_xml_find_down(rPr, "latin");
                fz_xml* ea = fz_xml_find_down(rPr, "ea");
                if (latin && XAtt(latin, "typeface")) rd.latin = XAtt(latin, "typeface");
                if (ea && XAtt(ea, "typeface")) rd.ea = XAtt(ea, "typeface");
            }
            fz_font* latinFont = r->ResolveFamily(rd.latin, rd.bold, rd.italic);
            fz_font* eaFont = (rd.ea && rd.ea[0]) ? r->ResolveFamily(rd.ea, rd.bold, rd.italic) : latinFont;
            fz_xml* t = fz_xml_find_down(node, "t");
            if (t) {
                // fz_xml_text only answers for text items, so step into the element
                const char* txt = fz_xml_text(fz_xml_down(t));
                ChipsFromText(r, txt, latinFont, eaFont, rd, chips);
            }
        }
    }
    // greedy wrap inside the paragraph
    int lineStart = paraFirstChip;
    float x = 0, maxSz = 0;
    int lastSpace = -1;
    for (int i = paraFirstChip; i < len(chips); i++) {
        Chip& c = chips[i];
        float adv = c.adv * c.size;
        if (c.uni == ' ') lastSpace = i;
        if ((x + adv > availW) && (i > lineStart)) {
            int breakAt = (lastSpace >= lineStart) ? lastSpace + 1 : i;
            CloseLine(chips, lines, lineStart, breakAt, pp, def.size * autoFit);
            lineStart = breakAt;
            x = 0;
            maxSz = 0;
            lastSpace = -1;
            if (breakAt < i + 1) {
                i = breakAt - 1;
                continue;
            }
        }
        x += adv;
        if (c.size > maxSz) maxSz = c.size;
    }
    if (len(chips) > lineStart) {
        CloseLine(chips, lines, lineStart, len(chips), pp, def.size * autoFit);
    }
    int firstLine = -1;
    for (int i = len(lines) - 1; i >= 0; i--) {
        if (lines[i].start >= paraFirstChip) {
            firstLine = i;
        } else {
            break;
        }
    }
    if (firstLine >= 0) {
        lines[firstLine].before = pp.before;
        lines[firstLine].hasBullet = pp.hasBullet;
        lines[firstLine].bulletGid = pp.bulletGid;
        lines[firstLine].bulletFont = pp.bulletFont;
        lines[firstLine].bulletCol = pp.bulletCol;
        lines[firstLine].bulletSize = pp.bulletSize;
        lines[len(lines) - 1].after = pp.after;
    }
}

static float LinesHeight(const Vec<LineInfo>& lines) {
    float h = 0;
    for (int i = 0; i < len(lines); i++) h += lines[i].before + lines[i].height + lines[i].after;
    return h;
}

static void DrawChipText(Renderer* r, fz_font* font, int gid, int uni, float size, Rgb col, float alpha, float x,
                         float baseline) {
    fz_context* ctx = r->ctx;
    fz_text* text = fz_new_text(ctx);
    fz_try(ctx) {
        fz_matrix trm = fz_make_matrix(size, 0, 0, -size, x, baseline);
        fz_show_glyph(ctx, text, font, trm, gid, uni, 0, 0, FZ_BIDI_NEUTRAL, FZ_LANG_UNSET);
        float c[3] = {col.r, col.g, col.b};
        fz_fill_text(ctx, r->dev, text, fz_identity, fz_device_rgb(ctx), c, alpha, fz_default_color_params);
    }
    fz_always(ctx) {
        fz_drop_text(ctx, text);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
    }
}

static void DrawTextBody(Renderer* r, fz_xml* txBody, fz_rect box, const RunDefaults& def) {
    if (!txBody) return;
    fz_context* ctx = r->ctx;
    fz_xml* bodyPr = fz_xml_find_down(txBody, "bodyPr");
    float lIns = XAttF(bodyPr, "lIns", 91440) * kEmuToPt;
    float rIns = XAttF(bodyPr, "rIns", 91440) * kEmuToPt;
    float tIns = XAttF(bodyPr, "tIns", 45720) * kEmuToPt;
    float bIns = XAttF(bodyPr, "bIns", 45720) * kEmuToPt;
    const char* anchor = XAtt(bodyPr, "anchor");
    float autoFit = 1;
    fz_xml* normAutofit = fz_xml_find_down(bodyPr, "normAutofit");
    if (normAutofit) {
        float scale = XAttF(normAutofit, "fontScale", 100000.0f);
        if (scale > 1000 && scale < 100000) autoFit = scale / 100000.0f;
    }
    float availW = RW(box) - lIns - rIns;
    if (availW < 8) availW = RW(box);

    Vec<Chip> chips;
    Vec<LineInfo> lines;
    for (fz_xml* p = fz_xml_find_down(txBody, "p"); p; p = fz_xml_find_next(p, "p")) {
        ParaProps pp;
        fz_xml* pPr = fz_xml_find_down(p, "pPr");
        if (pPr) {
            const char* algn = XAtt(pPr, "algn");
            if (algn) {
                if (strcmp(algn, "ctr") == 0) pp.align = 1;
                else if (strcmp(algn, "r") == 0) pp.align = 2;
            }
            pp.marL = XAttF(pPr, "marL", 0) * kEmuToPt;
            fz_xml* spcBef = fz_xml_find_down(pPr, "spcBef");
            if (spcBef) {
                fz_xml* pts = fz_xml_find_down(spcBef, "spcPts");
                if (pts) pp.before = XAttF(pts, "val", 0) / 100.0f;
            }
            fz_xml* spcAft = fz_xml_find_down(pPr, "spcAft");
            if (spcAft) {
                fz_xml* pts = fz_xml_find_down(spcAft, "spcPts");
                if (pts) pp.after = XAttF(pts, "val", 0) / 100.0f;
            }
            fz_xml* lnSpc = fz_xml_find_down(pPr, "lnSpc");
            if (lnSpc) {
                fz_xml* pct = fz_xml_find_down(lnSpc, "spcPct");
                if (pct) pp.lineSpc = XAttF(pct, "val", 100000.0f) / 100000.0f * 1.2f;
                fz_xml* pts = fz_xml_find_down(lnSpc, "spcPts");
                if (pts) {
                    float sz = def.size > 0 ? def.size : 18;
                    pp.lineSpc = (XAttF(pts, "val", 0) / 100.0f) / sz;
                }
            }
            fz_xml* buChar = fz_xml_find_down(pPr, "buChar");
            if (buChar) {
                const char* ch = XAtt(buChar, "char");
                if (ch && ch[0]) {
                    int uni = 0;
                    fz_chartorune(&uni, ch);
                    int gid = 0;
                    fz_font* bf = r->ResolveFamily(def.latin, false, false);
                    bf = FontForChar(r, bf, uni, &gid);
                    pp.hasBullet = true;
                    pp.bulletGid = gid;
                    pp.bulletFont = bf;
                    pp.bulletCol = def.col;
                    pp.bulletSize = def.size * autoFit;
                }
            }
            fz_xml* buNone = fz_xml_find_down(pPr, "buNone");
            if (buNone) pp.hasBullet = false;
        }
        AppendParagraph(r, p, def, availW - pp.marL, pp, autoFit, chips, lines);
    }
    float total = LinesHeight(lines);
    float y = box.y0 + tIns;
    if (anchor && strcmp(anchor, "ctr") == 0) {
        y = box.y0 + (RH(box) - total) * 0.5f;
    } else if (anchor && strcmp(anchor, "b") == 0) {
        y = box.y1 - bIns - total;
    }
    for (int i = 0; i < len(lines); i++) {
        const LineInfo& li = lines[i];
        y += li.before;
        float baseline = y + li.height * 0.78f;
        float x = box.x0 + lIns + li.leftIndent;
        if (li.align == 1) x += (availW - li.width) * 0.5f;
        else if (li.align == 2) x += (availW - li.width);
        if (li.hasBullet && li.bulletFont) {
            float bx = box.x0 + lIns + li.leftIndent * 0.25f;
            DrawChipText(r, li.bulletFont, li.bulletGid, li.bulletGid, li.bulletSize, li.bulletCol, 1, bx, baseline);
        }
        for (int k = li.start; k < li.start + li.count; k++) {
            const Chip& c = chips[k];
            if (c.font && c.gid > 0 && c.uni != ' ') {
                DrawChipText(r, c.font, c.gid, c.uni, c.size, c.col, c.alpha, x, baseline);
                if (c.underline) {
                    fz_path* up = fz_new_path(ctx);
                    fz_moveto(ctx, up, x, baseline + c.size * 0.12f);
                    fz_lineto(ctx, up, x + c.adv * c.size, baseline + c.size * 0.12f);
                    fz_stroke_state ss = fz_default_stroke_state;
                    ss.linewidth = c.size * 0.05f;
                    float col[3] = {c.col.r, c.col.g, c.col.b};
                    fz_stroke_path(ctx, r->dev, up, &ss, fz_identity, fz_device_rgb(ctx), col, c.alpha,
                                   fz_default_color_params);
                    fz_drop_path(ctx, up);
                }
            }
            x += c.adv * c.size;
        }
        y += li.height + li.after;
    }
    VecClear(chips);
    VecClear(lines);
}

//--- shapes ------------------------------------------------------------------

// <a:off>/<a:ext> inside the xfrm of sp/pic/grpSp
static bool XfrmRect(fz_xml* xfrm, fz_rect* out) {
    fz_xml* off = Child(xfrm, "off");
    fz_xml* ext = Child(xfrm, "ext");
    if (!off || !ext) return false;
    float x = XAttF(off, "x", 0) * kEmuToPt;
    float y = XAttF(off, "y", 0) * kEmuToPt;
    float cx = XAttF(ext, "cx", 0) * kEmuToPt;
    float cy = XAttF(ext, "cy", 0) * kEmuToPt;
    if (cx <= 0 && cy <= 0) return false;
    *out = fz_make_rect(x, y, x + cx, y + cy);
    return true;
}

static fz_xml* PhOf(fz_xml* sp) {
    fz_xml* nv = Child(sp, "nvSpPr");
    fz_xml* nvPr = Child(nv, "nvPr");
    return Child(nvPr, "ph");
}

// placeholder of the layout/master with the same idx (or the same type)
static fz_xml* FindPlaceholderSp(fz_xml* spTree, const char* type, const char* idx) {
    if (!spTree) return nullptr;
    fz_xml* byType = nullptr;
    for (fz_xml* sp = Child(spTree, "sp"); sp; sp = fz_xml_find_next(sp, "sp")) {
        fz_xml* ph = PhOf(sp);
        if (!ph) continue;
        const char* phIdx = XAtt(ph, "idx");
        const char* phType = XAtt(ph, "type");
        if (idx && phIdx && strcmp(idx, phIdx) == 0) return sp;
        if (!idx && type && phType && strcmp(type, phType) == 0 && !byType) byType = sp;
    }
    return byType;
}

static bool ShapeRectWithInheritance(fz_xml* spPr, fz_xml* ph, fz_xml* layoutSpTree, fz_xml* masterSpTree,
                                    fz_rect* out) {
    if (XfrmRect(Child(spPr, "xfrm"), out)) return true;
    if (!ph) return false;
    const char* type = XAtt(ph, "type");
    const char* idx = XAtt(ph, "idx");
    fz_xml* lsp = FindPlaceholderSp(layoutSpTree, type, idx);
    if (lsp && XfrmRect(Child(Child(lsp, "spPr"), "xfrm"), out)) return true;
    fz_xml* msp = FindPlaceholderSp(masterSpTree, type, idx);
    if (msp && XfrmRect(Child(Child(msp, "spPr"), "xfrm"), out)) return true;
    return false;
}

static void DrawFillPath(Renderer* r, fz_path* path, const FillSpec& f, float alpha) {
    if (f.kind == 0) return;
    fz_context* ctx = r->ctx;
    Rgb c = f.c0;
    float a = f.a0 * alpha;
    if (f.kind == 2) {
        // M0 approximation: blended average of the first and last gradient stop
        c.r = (f.c0.r + f.c1.r) * 0.5f;
        c.g = (f.c0.g + f.c1.g) * 0.5f;
        c.b = (f.c0.b + f.c1.b) * 0.5f;
        a = (f.a0 + f.a1) * 0.5f * alpha;
    }
    float col[3] = {c.r, c.g, c.b};
    fz_fill_path(ctx, r->dev, path, 0, fz_identity, fz_device_rgb(ctx), col, a, fz_default_color_params);
}

static void DrawStrokePath(Renderer* r, fz_path* path, const LineSpec& ln) {
    if (!ln.has || ln.w <= 0) return;
    fz_context* ctx = r->ctx;
    fz_stroke_state ss = fz_default_stroke_state;
    ss.linewidth = ln.w;
    float col[3] = {ln.c.r, ln.c.g, ln.c.b};
    fz_stroke_path(ctx, r->dev, path, &ss, fz_identity, fz_device_rgb(ctx), col, ln.a, fz_default_color_params);
}

static void RenderPic(Renderer* r, fz_xml* pic, const char* part, const Xf& xf) {
    fz_context* ctx = r->ctx;
    fz_xml* spPr = Child(pic, "spPr");
    fz_rect rect;
    if (!XfrmRect(Child(spPr, "xfrm"), &rect)) return;
    rect = xf.Apply(rect);
    if (RW(rect) <= 0.5f || RH(rect) <= 0.5f) return;
    fz_xml* blipFill = Child(pic, "blipFill");
    fz_xml* blip = Child(blipFill, "blip");
    const char* embed = blip ? XAtt(blip, "r:embed") : nullptr;
    if (!embed) embed = blip ? XAtt(blip, "r:link") : nullptr;
    if (!embed) return;
    char* target = RelTargetById(ctx, r->zip, part, embed);
    if (!target) return;
    fz_buffer* buf = nullptr;
    fz_image* img = nullptr;
    fz_try(ctx) {
        buf = ReadEntry(ctx, r->zip, target);
        if (buf) img = fz_new_image_from_buffer(ctx, buf);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
        img = nullptr;
    }
    fz_free(ctx, target);
    fz_drop_buffer(ctx, buf);
    if (!img) return;
    float fl = 0, ft = 0, fr = 0, fb = 0;
    fz_xml* srcRect = Child(blipFill, "srcRect");
    if (srcRect) {
        fl = XAttF(srcRect, "l", 0) / 100000.0f;
        ft = XAttF(srcRect, "t", 0) / 100000.0f;
        fr = XAttF(srcRect, "r", 0) / 100000.0f;
        fb = XAttF(srcRect, "b", 0) / 100000.0f;
    }
    float keepW = ClampF(1.0f - fl - fr, 0.05f, 1.0f);
    float keepH = ClampF(1.0f - ft - fb, 0.05f, 1.0f);
    float fullW = RW(rect) / keepW;
    float fullH = RH(rect) / keepH;
    fz_matrix ctm = fz_concat(fz_scale(fullW, fullH), fz_translate(rect.x0 - fl * fullW, rect.y0 - ft * fullH));
    fz_path* clip = fz_new_path(ctx);
    PathRect(ctx, clip, rect);
    fz_try(ctx) {
        fz_clip_path(ctx, r->dev, clip, 0, fz_identity, fz_infinite_rect);
        fz_fill_image(ctx, r->dev, img, ctm, 1.0f, fz_default_color_params);
        fz_pop_clip(ctx, r->dev);
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
    }
    fz_drop_path(ctx, clip);
    fz_drop_image(ctx, img);
}

static void RenderSp(Renderer* r, fz_xml* sp, const Xf& xf, const char* part, fz_xml* layoutSpTree,
                     fz_xml* masterSpTree) {
    fz_context* ctx = r->ctx;
    fz_xml* spPr = Child(sp, "spPr");
    if (!spPr) return;
    fz_xml* ph = PhOf(sp);
    const char* phType = XAtt(ph, "type");
    bool isTitle = phType && (strcmp(phType, "title") == 0 || strcmp(phType, "ctrTitle") == 0);
    fz_rect rect;
    if (!ShapeRectWithInheritance(spPr, ph, layoutSpTree, masterSpTree, &rect)) return;
    rect = xf.Apply(rect);
    if (RW(rect) <= 0.2f || RH(rect) <= 0.2f) return;

    fz_xml* prstGeom = Child(spPr, "prstGeom");
    const char* prst = prstGeom ? XAtt(prstGeom, "prst") : nullptr;
    FillSpec fill = ParseFillSpec(spPr, &r->theme);
    LineSpec ln = ParseLineSpec(spPr, &r->theme);

    if (fill.kind != 0 || ln.has) {
        fz_path* path = fz_new_path(ctx);
        if (prst && strcmp(prst, "ellipse") == 0) {
            PathEllipse(ctx, path, rect);
        } else if (prst && strcmp(prst, "roundRect") == 0) {
            float rad = 0;
            fz_xml* avLst = Child(prstGeom, "avLst");
            fz_xml* gd = avLst ? fz_xml_find_dfs(avLst, "gd", "name", "adj") : nullptr;
            if (gd) rad = XAttF(gd, "fmla", 16667) / 100000.0f * RH(rect);
            if (rad <= 0) rad = RH(rect) * 0.16667f;
            PathRoundRect(ctx, path, rect, rad);
        } else if (prst && (strcmp(prst, "line") == 0 || strcmp(prst, "straightConnector1") == 0)) {
            fz_moveto(ctx, path, rect.x0, rect.y0);
            fz_lineto(ctx, path, rect.x1, rect.y1);
        } else {
            PathRect(ctx, path, rect);
        }
        DrawFillPath(r, path, fill, 1.0f);
        DrawStrokePath(r, path, ln);
        fz_drop_path(ctx, path);
    }

    fz_xml* txBody = Child(sp, "txBody");
    if (!txBody) return;
    RunDefaults def;
    def.size = isTitle ? r->titleSz : r->bodySz;
    def.col = r->defColor;
    def.alpha = r->defAlpha;
    def.latin = isTitle ? r->theme.majorLatin : r->theme.minorLatin;
    def.ea = isTitle ? r->theme.majorEa : r->theme.minorEa;
    DrawTextBody(r, txBody, rect, def);
}

static void RenderSpTree(Renderer* r, fz_xml* spTree, const char* part, const Xf& xf, fz_xml* layoutSpTree,
                         fz_xml* masterSpTree) {
    if (!spTree) return;
    for (fz_xml* node = fz_xml_down(spTree); node; node = fz_xml_next(node)) {
        const char* tag = fz_xml_tag(node);
        if (!tag) continue;
        if (strcmp(tag, "sp") == 0 || strcmp(tag, "cxnSp") == 0) {
            RenderSp(r, node, xf, part, layoutSpTree, masterSpTree);
        } else if (strcmp(tag, "pic") == 0) {
            RenderPic(r, node, part, xf);
        } else if (strcmp(tag, "grpSp") == 0) {
            fz_xml* grpSpPr = Child(node, "grpSpPr");
            fz_xml* xfrm = Child(grpSpPr, "xfrm");
            fz_rect gr;
            if (!XfrmRect(xfrm, &gr)) continue;
            fz_rect ch{};
            bool haveCh = XfrmRect(nullptr, &ch); // placeholder, overwritten below
            (void)haveCh;
            fz_xml* chOff = Child(xfrm, "chOff");
            fz_xml* chExt = Child(xfrm, "chExt");
            if (!chOff || !chExt) continue;
            float chX = XAttF(chOff, "x", 0) * kEmuToPt;
            float chY = XAttF(chOff, "y", 0) * kEmuToPt;
            float chCx = XAttF(chExt, "cx", 0) * kEmuToPt;
            float chCy = XAttF(chExt, "cy", 0) * kEmuToPt;
            Xf inner;
            inner.sx = chCx > 0 ? RW(gr) / chCx : 1;
            inner.sy = chCy > 0 ? RH(gr) / chCy : 1;
            inner.tx = gr.x0 - chX * inner.sx;
            inner.ty = gr.y0 - chY * inner.sy;
            RenderSpTree(r, node, part, XfCombine(xf, inner), layoutSpTree, masterSpTree);
        }
        // graphicFrame (tables, charts) is not rendered in M0
    }
}

static bool BackgroundOf(fz_xml* doc, fz_xml* spTreeOwner, const Theme* th, Rgb* out, float* alpha) {
    if (!doc) return false;
    fz_xml* root = fz_xml_root(doc);
    fz_xml* cSld = fz_xml_find_dfs(root, "cSld", nullptr, nullptr);
    fz_xml* bg = Child(cSld, "bg");
    fz_xml* bgPr = Child(bg, "bgPr");
    fz_xml* solid = Child(bgPr, "solidFill");
    if (solid && ParseSolidFill(solid, th, out, alpha)) return true;
    (void)spTreeOwner;
    return false;
}

//--- slide driver ------------------------------------------------------------

static void MasterTextDefaults(fz_xml* masterDoc, Renderer* r) {
    if (!masterDoc) return;
    fz_xml* root = fz_xml_root(masterDoc);
    fz_xml* txStyles = fz_xml_find_dfs(root, "txStyles", nullptr, nullptr);
    if (!txStyles) return;
    fz_xml* titleStyle = fz_xml_find_down(txStyles, "titleStyle");
    fz_xml* bodyStyle = fz_xml_find_down(txStyles, "bodyStyle");
    fz_xml* titlePr = Child(Child(titleStyle, "lvl1pPr"), "defRPr");
    fz_xml* bodyPr = Child(Child(bodyStyle, "lvl1pPr"), "defRPr");
    if (titlePr) {
        float sz = XAttF(titlePr, "sz", 0);
        if (sz > 0) r->titleSz = sz / 100.0f;
    }
    if (bodyPr) {
        float sz = XAttF(bodyPr, "sz", 0);
        if (sz > 0) r->bodySz = sz / 100.0f;
        fz_xml* solid = Child(bodyPr, "solidFill");
        if (solid && ParseSolidFill(solid, &r->theme, &r->defColor, &r->defAlpha)) {
            // picked up
        }
    }
    fz_xml* tSolid = Child(titlePr, "solidFill");
    Rgb tc;
    float ta = 1;
    if (tSolid && ParseSolidFill(tSolid, &r->theme, &tc, &ta) && !bodyPr) {
        r->defColor = tc;
        r->defAlpha = ta;
    }
    if (r->defColor.r == 0 && r->defColor.g == 0 && r->defColor.b == 0) {
        Rgb tx1;
        if (r->theme.Find("tx1", &tx1)) r->defColor = tx1;
    }
}

static bool RenderSlide(Renderer* r, const char* slidePart, fz_rect pageBox) {
    fz_context* ctx = r->ctx;
    fz_xml* slideDoc = LoadPartXml(ctx, r->zip, slidePart);
    if (!slideDoc) return false;
    char* layoutPart = RelTargetByType(ctx, r->zip, slidePart, "slideLayout");
    fz_xml* layoutDoc = layoutPart ? LoadPartXml(ctx, r->zip, layoutPart) : nullptr;
    char* masterPart = nullptr;
    fz_xml* masterDoc = nullptr;
    if (layoutPart) {
        masterPart = RelTargetByType(ctx, r->zip, layoutPart, "slideMaster");
        if (masterPart) masterDoc = LoadPartXml(ctx, r->zip, masterPart);
    }
    if (masterPart) {
        char* themePart = RelTargetByType(ctx, r->zip, masterPart, "theme");
        if (themePart) {
            fz_xml* themeDoc = LoadPartXml(ctx, r->zip, themePart);
            ParseTheme(ctx, themeDoc, &r->theme);
            fz_drop_xml(ctx, themeDoc);
            fz_free(ctx, themePart);
        }
    }
    MasterTextDefaults(masterDoc, r);

    fz_xml* slideRoot = fz_xml_root(slideDoc);
    fz_xml* cSld = fz_xml_find_dfs(slideRoot, "cSld", nullptr, nullptr);
    fz_xml* spTree = Child(cSld, "spTree");
    fz_xml* layoutSpTree = layoutDoc ? Child(fz_xml_find_dfs(fz_xml_root(layoutDoc), "cSld", nullptr, nullptr), "spTree")
                                     : nullptr;
    fz_xml* masterSpTree = masterDoc ? Child(fz_xml_find_dfs(fz_xml_root(masterDoc), "cSld", nullptr, nullptr), "spTree")
                                     : nullptr;

    Rgb bg{1, 1, 1};
    float bgA = 1;
    if (!BackgroundOf(slideDoc, nullptr, &r->theme, &bg, &bgA)) {
        if (!BackgroundOf(layoutDoc, nullptr, &r->theme, &bg, &bgA)) {
            BackgroundOf(masterDoc, nullptr, &r->theme, &bg, &bgA);
        }
    }
    fz_path* bgPath = fz_new_path(ctx);
    PathRect(ctx, bgPath, pageBox);
    float col[3] = {bg.r, bg.g, bg.b};
    fz_fill_path(ctx, r->dev, bgPath, 0, fz_identity, fz_device_rgb(ctx), col, bgA, fz_default_color_params);
    fz_drop_path(ctx, bgPath);

    RenderSpTree(r, spTree, slidePart, Xf(), layoutSpTree, masterSpTree);

    fz_drop_xml(ctx, slideDoc);
    fz_drop_xml(ctx, layoutDoc);
    fz_drop_xml(ctx, masterDoc);
    fz_free(ctx, layoutPart);
    fz_free(ctx, masterPart);
    return true;
}

//--- entry point -------------------------------------------------------------

// Renders the presentation at srcPath into a PDF written to dstPath.
// Returns false when the file can't be read or no slide could be rendered.
bool ConvertToPdfFile(Str srcPath, Str dstPath) {
    auto t0 = TimeGet();
    int nBytes = 0;
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (!ctx) return false;
    fz_register_document_handlers(ctx);
    Renderer r;
    r.ctx = ctx;
    fz_archive* zip = nullptr;
    Str fileData = {};
    fz_xml* presDoc = nullptr;
    pdf_document* pdf = nullptr;
    fz_device* dev = nullptr;
    pdf_obj* resources = nullptr;
    fz_buffer* contents = nullptr;
    fz_buffer* outBuf = nullptr;
    fz_output* out = nullptr;
    pdf_obj* pageObj = nullptr;
    char* presRels = nullptr;
    int nPages = 0;
    fz_var(zip);
    fz_var(fileData);
    fz_var(presDoc);
    fz_var(pdf);
    fz_var(dev);
    fz_var(resources);
    fz_var(contents);
    fz_var(outBuf);
    fz_var(out);
    fz_var(pageObj);
    fz_try(ctx) {
        // .pptx is an OPC (zip) package; read it once into memory and open the
        // package from there, so the entry names are exactly the part names we
        // resolve relationships against and no file handle stays open
        fileData = file::ReadFile(srcPath);
        if (len(fileData) == 0) fz_throw(ctx, FZ_ERROR_FORMAT, "cannot read %s", srcPath.s);
        zip = fz_open_zip_archive_with_memory(ctx, (const unsigned char*)fileData.s, (size_t)len(fileData));
        r.zip = zip;
        presDoc = LoadPartXml(ctx, zip, "ppt/presentation.xml");
        if (!presDoc) fz_throw(ctx, FZ_ERROR_FORMAT, "no ppt/presentation.xml");
        fz_xml* presRoot = fz_xml_root(presDoc);
        fz_xml* sldSz = fz_xml_find_dfs(presRoot, "sldSz", nullptr, nullptr);
        float pageW = XAttF(sldSz, "cx", 9144000.0f) * kEmuToPt;
        float pageH = XAttF(sldSz, "cy", 6858000.0f) * kEmuToPt;
        fz_rect pageBox = fz_make_rect(0, 0, pageW, pageH);
        pdf = pdf_create_document(ctx);
        fz_xml* sldIdLst = fz_xml_find_dfs(presRoot, "sldIdLst", nullptr, nullptr);
        for (fz_xml* sldId = Child(sldIdLst, "sldId"); sldId; sldId = fz_xml_find_next(sldId, "sldId")) {
            const char* rid = XAtt(sldId, "r:id");
            if (!rid) continue;
            char* slidePart = RelTargetById(ctx, zip, "ppt/presentation.xml", rid);
            if (!slidePart) continue;
            dev = pdf_page_write(ctx, pdf, pageBox, &resources, &contents);
            r.dev = dev;
            bool ok = RenderSlide(&r, slidePart, pageBox);
            fz_close_device(ctx, dev);
            fz_drop_device(ctx, dev);
            dev = nullptr;
            r.dev = nullptr;
            fz_free(ctx, slidePart);
            if (!ok) {
                pdf_drop_obj(ctx, resources);
                resources = nullptr;
                fz_drop_buffer(ctx, contents);
                contents = nullptr;
                continue;
            }
            pageObj = pdf_add_page(ctx, pdf, pageBox, 0, resources, contents);
            pdf_insert_page(ctx, pdf, -1, pageObj);
            pdf_drop_obj(ctx, pageObj);
            pageObj = nullptr;
            pdf_drop_obj(ctx, resources);
            resources = nullptr;
            fz_drop_buffer(ctx, contents);
            contents = nullptr;
            nPages++;
        }
        if (nPages == 0) fz_throw(ctx, FZ_ERROR_FORMAT, "no slides rendered");
        // embed only the glyphs the slides actually use; without this a CJK
        // font (or a .ttc collection) is embedded whole, tens of megabytes
        int* pageList = fz_malloc_array(ctx, nPages, int);
        for (int i = 0; i < nPages; i++) pageList[i] = i; // 0-based page numbers
        pdf_subset_fonts(ctx, pdf, nPages, pageList);
        fz_free(ctx, pageList);
        // serialize into memory and let the host write the file: MuPDF's own
        // file output can't open some Windows temp paths
        pdf_write_options opts{};
        pdf_parse_write_options(ctx, &opts, "compress");
        outBuf = fz_new_buffer(ctx, 64 * 1024);
        out = fz_new_output_with_buffer(ctx, outBuf);
        pdf_write_document(ctx, pdf, out, &opts);
        fz_close_output(ctx, out);
        unsigned char* data = nullptr;
        size_t n = fz_buffer_storage(ctx, outBuf, &data);
        bool wrote = n > 0 && file::WriteFile(dstPath, Str((char*)data, (int)n));
        nBytes = wrote ? (int)n : 0;
        if (!wrote) fz_throw(ctx, FZ_ERROR_FORMAT, "cannot write %s", dstPath.s);
    }
    fz_always(ctx) {
        r.FreeFonts();
        fz_free(ctx, presRels);
        fz_drop_device(ctx, dev);
        pdf_drop_obj(ctx, pageObj);
        pdf_drop_obj(ctx, resources);
        fz_drop_buffer(ctx, contents);
        fz_drop_output(ctx, out);
        fz_drop_buffer(ctx, outBuf);
        fz_drop_xml(ctx, presDoc);
        pdf_drop_document(ctx, pdf);
        fz_drop_archive(ctx, zip);
        str::Free(fileData);
    }
    fz_catch(ctx) {
        logf("pptx: conversion failed: %s\n", Str(fz_caught_message(ctx)));
        nPages = 0;
    }
    fz_drop_context(ctx);
    if (nPages > 0) {
        int ms = (int)TimeSinceInMs(t0);
        logf("pptx: rendered %d slides into a %d byte PDF in %d ms\n", nPages, nBytes, ms);
    }
    return nPages > 0;
}

} // namespace pptxfix