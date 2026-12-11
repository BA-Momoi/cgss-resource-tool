#ifndef _CGSS_CYSP_CONVERT_H
#define _CGSS_CYSP_CONVERT_H
#include <windows.h>

/* CGSS 小人动作包 cysp -> Spine JSON 转换。
 * cysp（room_spine_anim_* 解出来的 *.cysp）只是 Spine 2.1 的动画段，
 * 必须配合共享小人骨架 SPSprachen_N/s.skel 使用。 */

/* 把 cysp 里的全部动画记录拼进共享骨架 skel，输出新 skel（原动画保留） */
int cysp_merge_to_skel_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                         const wchar_t *out_skel);
/* 合并后直接转 Spine 3.6 JSON */
int cysp_convert_to_json_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                           const wchar_t *json_path, float scale);
/* 合并后直接转 Spine 3.8.75 JSON */
int cysp_convert_to_json_v38_w(const wchar_t *cysp_path, const wchar_t *skel_path,
                               const wchar_t *json_path, float scale);
/* 扫描目录下所有 *.cysp，按文件名末尾 N/S 变体合并进同目录
 * SPSprachen_N.skel / SPSprachen_s.skel，输出 SPSprachen_?_merged.skel/.json/_v38.json。
 * 返回成功合并的动画数量。 */
int merge_cysp_in_dir_w(const wchar_t *dir);

#endif
