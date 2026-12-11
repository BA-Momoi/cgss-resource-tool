// cysp_convert.c: CGSS 小人动作包(cysp) -> 合并进共享骨架 SPSprachen_N/s.skel
//
// cysp 文件结构（Cygames 系游戏通用，公主连结里同样格式）：
//   0x00  "cysp" 魔数
//   0x04  u32 0
//   0x08  u32 1
//   0x0c  u32 动画记录数
//   之后每个动画 0x20 字节元数据（从 0x20 起）：
//       u64 未知 + u64 记录大小 + u64 1 + u64 0
//   记录区从 0x20 + 记录数*0x20 开始，每条记录 = Spine 2.1 动画：
//       名字串(varint 长度+1) + 时间线体
// 共享小人骨架也是 Spine 2.1 二进制（44 字节 CGSS 头），骨骼/插槽索引一致，
// 所以把 cysp 记录直接拼到骨架动画列表后面就是合法 skel（同公主连结 base+battle 合并）。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "../hand/cysp_convert.h"
#include "../hand/spine_convert.h"

/* ---------------- 二进制读取（与 spine_convert.c 一致） ---------------- */
typedef struct {
    const unsigned char *b;
    long len;
    long pos;
    int err;
} Rd;

static int rd_byte(Rd *r){
    if (r->pos >= r->len){ r->err = 1; return 0; }
    return r->b[r->pos++];
}
static int rd_bool(Rd *r){ return rd_byte(r) != 0; }

static long rd_varint(Rd *r){
    int b = rd_byte(r);
    long result = b & 0x7f;
    if (b & 0x80){
        b = rd_byte(r); result |= (long)(b & 0x7f) << 7;
        if (b & 0x80){
            b = rd_byte(r); result |= (long)(b & 0x7f) << 14;
            if (b & 0x80){
                b = rd_byte(r); result |= (long)(b & 0x7f) << 21;
                if (b & 0x80){
                    b = rd_byte(r); result |= (long)(b & 0x7f) << 28;
                }
            }
        }
    }
    return result;
}
static long rd_int_opt(Rd *r, int opt){
    long v = rd_varint(r);
    return opt ? v : (v >> 1) ^ -(v & 1);
}
static int rd_u32(Rd *r, unsigned *out){
    if (r->pos + 4 > r->len){ r->err = 1; return -1; }
    *out = ((unsigned)r->b[r->pos] << 24) | ((unsigned)r->b[r->pos+1] << 16)
         | ((unsigned)r->b[r->pos+2] << 8) | (unsigned)r->b[r->pos+3];
    r->pos += 4;
    return 0;
}
static int rd_f32(Rd *r, float *out){
    union { unsigned u; float f; } v;
    if (rd_u32(r, &v.u) != 0) return -1;
    *out = v.f;
    return 0;
}
static int rd_i16(Rd *r, short *out){
    if (r->pos + 2 > r->len){ r->err = 1; return -1; }
    *out = (short)(((unsigned short)r->b[r->pos] << 8) | (unsigned short)r->b[r->pos+1]);
    r->pos += 2;
    return 0;
}
static char *rd_str(Rd *r){
    long n = rd_varint(r);
    if (r->err) return NULL;
    if (n == 0) return NULL;
    if (n == 1){
        char *s = (char*)malloc(1);
        if (s) s[0] = 0;
        return s;
    }
    n--;
    if (r->pos + n > r->len){ r->err = 1; return NULL; }
    char *s = (char*)malloc((size_t)n + 1);
    if (!s){ r->err = 1; return NULL; }
    memcpy(s, r->b + r->pos, (size_t)n);
    s[n] = 0;
    r->pos += n;
    return s;
}

static int rd_u64le(const unsigned char *b, long off, unsigned long long *out){
    unsigned long long v = 0;
    for (int i = 0; i < 8; i++) v |= (unsigned long long)b[off + i] << (8 * i);
    *out = v;
    return 0;
}

/* ---------------- 小工具 ---------------- */
static int load_file_w(const wchar_t *path, unsigned char **out, long *out_len){
    FILE *f = _wfopen(path, L"rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0){ fclose(f); return -1; }
    unsigned char *b = (unsigned char*)malloc((size_t)sz + 1);
    if (!b){ fclose(f); return -1; }
    if (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz){
        free(b); fclose(f); return -1;
    }
    fclose(f);
    *out = b;
    *out_len = sz;
    return 0;
}

static int save_file_w(const wchar_t *path, const unsigned char *b, long len){
    FILE *f = _wfopen(path, L"wb");
    if (!f) return -1;
    int ok = (len == 0 || fwrite(b, 1, (size_t)len, f) == (size_t)len);
    fclose(f);
    return ok ? 0 : -1;
}

static int varint_len(long v){
    int n = 1;
    while ((v & ~0x7fL) != 0){ v >>= 7; n++; }
    return n;
}
static void write_varint(unsigned char *dst, long v){
    while (1){
        int x = (int)(v & 0x7f);
        v >>= 7;
        if (v) x |= 0x80;
        *dst++ = (unsigned char)x;
        if (!v) break;
    }
}

/* ---------------- 定位骨架动画列表起始偏移 ---------------- */
static int skip_skin(Rd *r){
    long sc = rd_varint(r);
    if (r->err) return -1;
    for (long i = 0; i < sc; i++){
        rd_varint(r);            /* slot index */
        long ac = rd_varint(r);
        for (long j = 0; j < ac; j++){
            char *key = rd_str(r); free(key);
            char *name = rd_str(r); free(name);   /* 附件内部名字（可空） */
            int type = rd_byte(r);
            if (type == 0){      /* region */
                char *path = rd_str(r); free(path);
                float v;
                for (int k = 0; k < 7; k++) rd_f32(r, &v);   /* x,y,sx,sy,rot,w,h */
                unsigned c; rd_u32(r, &c);
            } else if (type == 1){ /* boundingbox */
                long vc = rd_varint(r);
                float v;
                for (long k = 0; k < vc; k++) rd_f32(r, &v);
            } else if (type == 2){ /* mesh */
                char *path = rd_str(r); free(path);
                unsigned c; rd_u32(r, &c);
                long uv = rd_varint(r); float v;
                for (long k = 0; k < uv; k++) rd_f32(r, &v);
                long nt = rd_varint(r); short s;
                for (long k = 0; k < nt; k++) rd_i16(r, &s);
                long nv = rd_varint(r);
                for (long k = 0; k < nv; k++) rd_f32(r, &v);
                rd_varint(r);    /* hull */
            } else if (type == 3){ /* skinned mesh */
                char *path = rd_str(r); free(path);
                unsigned c; rd_u32(r, &c);
                long uv = rd_varint(r); float v;
                for (long k = 0; k < uv; k++) rd_f32(r, &v);
                long nt = rd_varint(r); short s;
                for (long k = 0; k < nt; k++) rd_i16(r, &s);
                long vc = rd_varint(r);
                for (long k = 0; k < vc; k++){
                    float bcf; rd_f32(r, &bcf);
                    long bc = (long)bcf;
                    for (long m = 0; m < bc; m++){
                        float x, y, w;
                        rd_f32(r, &x); rd_f32(r, &y); rd_f32(r, &w);
                    }
                }
                rd_varint(r);    /* hull */
            } else {
                r->err = 1;
                return -1;
            }
            if (r->err) return -1;
        }
    }
    return r->err ? -1 : 0;
}

/* 解析骨架到动画列表前，返回动画计数 varint 的偏移；失败返回 -1 */
static long find_anim_off(const unsigned char *b, long len){
    if (len < 44) return -1;
    Rd r = { b, len, 44, 0 };
    long nb = rd_varint(&r);
    for (long i = 0; i < nb && !r.err; i++){
        char *name = rd_str(&r); free(name);
        rd_varint(&r);                       /* parent */
        float v;
        for (int k = 0; k < 6; k++) rd_f32(&r, &v);
        for (int k = 0; k < 4; k++) rd_bool(&r);
    }
    long nik = rd_varint(&r);
    for (long i = 0; i < nik && !r.err; i++){
        char *name = rd_str(&r); free(name);
        long bc = rd_varint(&r);
        for (long j = 0; j < bc; j++) rd_varint(&r);
        rd_varint(&r);                       /* target */
        float v; rd_f32(&r, &v);
        rd_byte(&r);
    }
    long nsl = rd_varint(&r);
    for (long i = 0; i < nsl && !r.err; i++){
        char *name = rd_str(&r); free(name);
        rd_varint(&r);                       /* bone */
        unsigned c; rd_u32(&r, &c);
        char *att = rd_str(&r); free(att);
        rd_bool(&r);
    }
    if (skip_skin(&r) != 0){
        return -1;
    }
    long nsk = rd_varint(&r);
    for (long i = 0; i < nsk && !r.err; i++){
        char *name = rd_str(&r); free(name);
        if (skip_skin(&r) != 0) return -1;
    }
    long nev = rd_varint(&r);
    for (long i = 0; i < nev && !r.err; i++){
        char *name = rd_str(&r); free(name);
        rd_int_opt(&r, 0);
        float v; rd_f32(&r, &v);
        char *sv = rd_str(&r); free(sv);
    }
    if (r.err) return -1;
    return r.pos;
}

/* ---------------- 合并 ---------------- */
int cysp_merge_to_skel_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                         const wchar_t *out_skel){
    unsigned char *cy = NULL, *sk = NULL;
    long cylen = 0, sklen = 0;
    if (load_file_w(cysp_path, &cy, &cylen) != 0 || load_file_w(skel_path, &sk, &sklen) != 0){
        free(cy); free(sk);
        return -1;
    }
    if (cylen < 0x60 || memcmp(cy, "cysp", 4) != 0){
        free(cy); free(sk); return -1;
    }

    unsigned count = 0;
    for (int i = 0; i < 4; i++) count |= (unsigned)cy[0x0c + i] << (8 * i);
    if (count > 4096){
        free(cy); free(sk); return -1;
    }
    long rec_start = 0x20 + (long)count * 0x20;
    if (rec_start > cylen){
        free(cy); free(sk); return -1;
    }

    unsigned long long total = 0;
    for (unsigned i = 0; i < count; i++){
        unsigned long long sz;
        rd_u64le(cy, 0x20 + (long)i * 0x20 + 8, &sz);
        if (sz == 0 || sz > 0x7fffffffULL){ free(cy); free(sk); return -1; }
        total += sz;
    }
    if ((long long)total != (long long)cylen - rec_start){
        free(cy); free(sk); return -1;
    }

    long anim_off = find_anim_off(sk, sklen);
    if (anim_off < 0){
        free(cy); free(sk); return -1;
    }
    Rd r = { sk, sklen, anim_off, 0 };
    long old_count = rd_varint(&r);
    if (r.err || old_count < 0 || old_count > 100000){ free(cy); free(sk); return -1; }
    long old_rec = r.pos;

    int clen = varint_len(old_count + (long)count);
    long out_len = anim_off + clen + (sklen - old_rec) + (cylen - rec_start);
    unsigned char *out = (unsigned char*)malloc((size_t)out_len);
    if (!out){ free(cy); free(sk); return -1; }
    memcpy(out, sk, (size_t)anim_off);
    write_varint(out + anim_off, old_count + (long)count);
    memcpy(out + anim_off + clen, sk + old_rec, (size_t)(sklen - old_rec));
    memcpy(out + anim_off + clen + (sklen - old_rec), cy + rec_start, (size_t)(cylen - rec_start));

    int rc = save_file_w(out_skel, out, out_len);
    free(out); free(cy); free(sk);
    return rc;
}

int cysp_convert_to_json_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                           const wchar_t *json_path, float scale){
    wchar_t tmp[1400];
    swprintf(tmp, 1400, L"%ls.tmp.skel", json_path);
    if (cysp_merge_to_skel_w(cysp_path, skel_path, tmp) != 0) return -1;
    int rc = convert_skel21_to_json_w(tmp, json_path, scale);
    _wremove(tmp);
    return rc;
}

int cysp_convert_to_json_v38_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                               const wchar_t *json_path, float scale){
    wchar_t tmp[1400];
    swprintf(tmp, 1400, L"%ls.tmp.skel", json_path);
    if (cysp_merge_to_skel_w(cysp_path, skel_path, tmp) != 0) return -1;
    int rc = convert_skel21_to_json_v38_w(tmp, json_path, scale);
    _wremove(tmp);
    return rc;
}

/* ---------------- 目录批量合并 ---------------- */
typedef struct {
    wchar_t path[1300];
    wchar_t base[256];
    int variant;      /* 0=N 1=s */
} CyFile;

static int push_tail(unsigned char **tail, long *taillen, long *tailcap,
                     const unsigned char *data, long n){
    if (*taillen + n > *tailcap){
        long nc = *tailcap ? *tailcap * 2 : 65536;
        while (nc < *taillen + n) nc *= 2;
        unsigned char *nt = (unsigned char*)realloc(*tail, (size_t)nc);
        if (!nt) return -1;
        *tail = nt;
        *tailcap = nc;
    }
    memcpy(*tail + *taillen, data, (size_t)n);
    *taillen += n;
    return 0;
}

static int name_seen(char **names, int n, const char *name){
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0) return 1;
    return 0;
}

int merge_cysp_in_dir_w(const wchar_t *dir){
    wchar_t pat[1300];
    /* AssetStudio 导出 TextAsset 时可能叫 *.cysp 或 *.cysp.bytes，都认 */
    swprintf(pat, 1300, L"%ls\\*.cysp*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;

    CyFile *files = NULL;
    int n = 0, cap = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const wchar_t *cy = wcsstr(fd.cFileName, L".cysp");
        if (!cy) continue;
        /* 只接受 .cysp / .cysp.bytes / .cysp.asset 这类后缀 */
        const wchar_t *tail = cy + 5;
        if (*tail != 0 && _wcsicmp(tail, L".bytes") != 0 &&
            _wcsicmp(tail, L".asset") != 0)
            continue;
        if (cy == fd.cFileName) continue;
        wchar_t v = cy[-1];      /* 变体字符：N / S */
        if (v != L'N' && v != L'n' && v != L'S' && v != L's') continue;
        if (n == cap){
            cap = cap ? cap * 2 : 16;
            CyFile *nf = (CyFile*)realloc(files, sizeof(CyFile) * (size_t)cap);
            if (!nf){ free(files); FindClose(h); return 0; }
            files = nf;
        }
        swprintf(files[n].path, 1300, L"%ls\\%ls", dir, fd.cFileName);
        wcscpy(files[n].base, fd.cFileName);
        files[n].variant = (v == L'S' || v == L's') ? 1 : 0;
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (n == 0){ free(files); return 0; }

    int total_added = 0;
    for (int variant = 0; variant < 2; variant++){
        int cnt_this = 0;
        for (int i = 0; i < n; i++) if (files[i].variant == variant) cnt_this++;
        if (cnt_this == 0) continue;

        const wchar_t *skel_names[2] = {
            variant ? L"SPSprachen_s.skel" : L"SPSprachen_N.skel",
            variant ? L"SPSprachen_s.skel.asset" : L"SPSprachen_N.skel.asset"
        };
        static const wchar_t *subs[] = { L"", L"模板示例(卯月杏)" };
        wchar_t skel_path[1300] = L"";
        for (int s = 0; s < 2 && !skel_path[0]; s++){
            for (int k = 0; k < 2 && !skel_path[0]; k++){
                swprintf(skel_path, 1300, L"%ls\\%ls\\%ls", dir, subs[s], skel_names[k]);
                if (GetFileAttributesW(skel_path) == INVALID_FILE_ATTRIBUTES) skel_path[0] = 0;
            }
        }
        if (!skel_path[0]){
            printf("  未找到 SPSprachen_%ls.skel(.asset)，跳过 cysp 合并\n", variant ? L"s" : L"N");
            continue;
        }

        unsigned char *sk = NULL;
        long sklen = 0;
        if (load_file_w(skel_path, &sk, &sklen) != 0) continue;
        long anim_off = find_anim_off(sk, sklen);
        if (anim_off < 0){ free(sk); continue; }
        Rd r = { sk, sklen, anim_off, 0 };
        long old_count = rd_varint(&r);
        if (r.err || old_count < 0 || old_count > 100000){ free(sk); continue; }
        long old_rec = r.pos;

        unsigned char *tail = NULL;
        long taillen = 0, tailcap = 0;
        char **names = NULL;
        int nnames = 0, namescap = 0;
        long added = 0;

        for (int i = 0; i < n; i++){
            if (files[i].variant != variant) continue;
            unsigned char *cy = NULL;
            long cylen = 0;
            if (load_file_w(files[i].path, &cy, &cylen) != 0) continue;
            if (cylen < 0x60 || memcmp(cy, "cysp", 4) != 0){ free(cy); continue; }
            unsigned count = 0;
            for (int k = 0; k < 4; k++) count |= (unsigned)cy[0x0c + k] << (8 * k);
            if (count > 4096){ free(cy); continue; }
            long rec_start = 0x20 + (long)count * 0x20;
            if (rec_start > cylen){ free(cy); continue; }
            unsigned long long total = 0;
            for (unsigned k = 0; k < count; k++){
                unsigned long long sz;
                rd_u64le(cy, 0x20 + (long)k * 0x20 + 8, &sz);
                if (sz == 0 || sz > 0x7fffffffULL){ total = 0; break; }
                total += sz;
            }
            if ((long long)total != (long long)cylen - rec_start){ free(cy); continue; }

            long cur = rec_start;
            for (unsigned k = 0; k < count; k++){
                unsigned long long sz;
                rd_u64le(cy, 0x20 + (long)k * 0x20 + 8, &sz);
                long size = (long)sz;
                Rd rr = { cy, cylen, cur, 0 };
                char *name = rd_str(&rr);
                int dup = (name == NULL) || name_seen(names, nnames, name);
                if (!dup && !rr.err){
                    if (push_tail(&tail, &taillen, &tailcap, cy + cur, size) == 0){
                        if (nnames == namescap){
                            namescap = namescap ? namescap * 2 : 16;
                            char **nn = (char**)realloc(names, sizeof(char*) * (size_t)namescap);
                            if (!nn){ free(name); free(cy); free(tail); free(sk); free(files); return 0; }
                            names = nn;
                        }
                        names[nnames++] = strdup(name);
                        added++;
                    }
                }
                free(name);
                cur += size;
            }
            free(cy);
        }

        if (added > 0){
            long new_count = old_count + added;
            int clen = varint_len(new_count);
            long out_len = anim_off + clen + (sklen - old_rec) + taillen;
            unsigned char *out = (unsigned char*)malloc((size_t)out_len);
            if (out){
                memcpy(out, sk, (size_t)anim_off);
                write_varint(out + anim_off, new_count);
                memcpy(out + anim_off + clen, sk + old_rec, (size_t)(sklen - old_rec));
                memcpy(out + anim_off + clen + (sklen - old_rec), tail, (size_t)taillen);

                wchar_t outbase[1300];
                swprintf(outbase, 1300, L"%ls\\SPSprachen_%ls_merged", dir, variant ? L"s" : L"N");
                wchar_t outskel[1400], outjson[1400], outv38[1400];
                swprintf(outskel, 1400, L"%ls.skel", outbase);
                swprintf(outjson, 1400, L"%ls.json", outbase);
                swprintf(outv38, 1400, L"%ls_v38.json", outbase);
                if (save_file_w(outskel, out, out_len) == 0){
                    int ok36 = convert_skel21_to_json_w(outskel, outjson, 0.5f) == 0;
                    int ok38 = convert_skel21_to_json_v38_w(outskel, outv38, 0.5f) == 0;
                    printf("  已合并 %ld 个动作 -> %ls%s%s\n", added,
                           wcsrchr(outskel, L'\\') ? wcsrchr(outskel, L'\\') + 1 : outskel,
                           ok36 ? "" : "（3.6 失败）", ok38 ? "" : "（3.8 失败）");
                    total_added += (int)added;
                }
                free(out);
            }
        }
        for (int i = 0; i < nnames; i++) free(names[i]);
        free(names);
        free(tail);
        free(sk);
    }
    free(files);
    return total_added;
}
