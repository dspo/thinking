// hashline Edit 机制：行锚定 patch + 内容指纹 TAG 校验 + 快照出处（seen lines）+
// stale 锚点恢复。文法与错误面对齐 oh-my-pi `crates/edit/src/modes/hashline`
// （PUT / CUT / MV / REM / 寄存器），兼容本仓早期 SWAP/DEL/INS.* 别名。
//
// 四层机制：
//   1. Tag 指纹：同一内容恒得同一 tag（LF 归一 + 去行尾空白 + 忽略结尾换行）。
//   2. 快照库（SnapshotStore，进程局部）：Read/Write/Grep 每次展示文件即记录一个版本
//      （全文 + tag + 模型「真正看到过」的行号集合 seen）。Edit 时：
//        - tag 命中当前文件 → 锚定的行必须在 seen 内，否则拒绝并揭示那些行的真实内容，
//          模型核对后原样重试即可成功（unseen-lines 守卫）；
//        - tag 过期 → 用快照与现文件的「未变动行」映射重定位锚点（Recovery），目标行
//          本身被改过才拒绝；拒绝时回赠当前 tag + 锚点附近的编号行，模型可直接换头重发；
//        - tag 从未铸造 → 同上回赠当前 tag 与行。
//   3. patch 文法：`[path#TAG]` section（可多文件）+ `PUT N.=M:` / `PUT <N:` / `PUT >N:` /
//      `CUT N.=M [@r]` / `PUT … @r` / `MV DEST` / `REM`；体行 `+TEXT`；带 `+` 前缀的指令形状行
//      fail closed（字面写入须 `+\` 转义）。
//   4. 响应：`[path#newtag]` + 以新文件行号编号的预览行（模型据此直接连编下一发），
//      响应里出现的行登记为新 tag 的 seen。
//
// 纯机制层（std::expected 错误面，无可捕获异常）；JS 绑定见 edit_module.cpp（engine:edit）。
// 核心契约：patch 里的行号一律引用 section 头 tag 所指版本；一个 patch 的全部 section
// 先全部在内存校验/应用（任一失败不落盘），再按序原子写。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace thinking::edit {

// ---- 内容指纹 ----

// 6 位大写 hex tag：内容先做 LF 归一（剥 BOM、CRLF/孤立 CR → LF），再逐行去掉
// 行尾空白（空格/tab/'\r'），最后忽略文件结尾换行符，取 XXH32（seed 0）低 24 位。
// 「忽略结尾换行符」使 engine:fs read_file（getline 语义）与原始字节形状同 tag。
[[nodiscard]] std::string Tag(std::string_view content);

// 原始文件字节 → tag（Tag 自带 LF 归一；与 Tag(NormalizeToLf(raw)) 等价）。
[[nodiscard]] std::string TagOfRawFile(std::string_view raw);

// LF 归一：剥前导 BOM，CRLF → LF，孤立 CR → LF。
[[nodiscard]] std::string NormalizeToLf(std::string_view raw);

[[nodiscard]] bool DetectCrlf(std::string_view raw);
[[nodiscard]] bool HasBom(std::string_view raw);

// 写盘风格还原：恢复原文件的 BOM / CRLF 行尾。结尾换行属于内容本身（文本形状约定：
// 末行换行终止 ⇔ 文本以 '\n' 结尾），不在此补。
[[nodiscard]] std::string Persist(std::string_view lf_text, bool crlf, bool bom);

// getline 语义切行：'\n' 分隔，结尾换行不产空行（"a\nb\n" → 2 行；"a\nb\n\n" → 3 行，末行空）。
[[nodiscard]] std::vector<std::string_view> SplitLines(std::string_view text);

// 文本形状约定（无损）：引擎内与快照库里所有全文都是 NormalizeToLf(raw)——以 '\n' 结尾 ⇔ 末行
// 换行终止；SplitLines 再切回同一行数组；Apply 的输出保持该结尾标志。

// ---- 寄存器（CUT 捕获 / PUT 粘贴）----

// 名字 → 行数组；"" 为匿名寄存器（单次 patch 内有效，每次 EditPatch 开始时清空；
// 具名寄存器跨调用保留）。
using Registers = std::map<std::string, std::vector<std::string>>;

// ---- patch 模型 ----

// gap 插入落点：锚行前 / 锚行后 / 文件头 / 文件尾。
enum class Gap { None, Before, After, Head, Tail };

struct Op {
    enum class Kind {
        Put,    // `PUT N.=M:` + 体 / `PUT <N:` / `PUT >N:` + 体
        Cut,    // `CUT N.=M [@r]`：删除并捕获到寄存器
        Paste,  // `PUT N.=M @r` / `PUT <N @r` / `PUT >N @r`：寄存器粘贴（无体）
        Rem,    // `REM`：删除文件
        Mv,     // `MV DEST`：本 section 的行编辑落盘到 DEST 并移除源文件
    };
    Kind kind = Kind::Put;
    // 区间目标（Put/Cut/Paste span）：1 起始闭区间 [start, end]。
    bool span = false;
    std::size_t start = 0;
    std::size_t end = 0;
    // gap 目标（Put/Paste）：Before/After 以 anchor（1 起始）为锚；Head/Tail 无锚。
    Gap gap = Gap::None;
    std::size_t anchor = 0;
    // Put 的体行（已剥 `+`，不带行尾符）。
    std::vector<std::string> body;
    // Cut 的捕获目标 / Paste 的来源寄存器（"" = 匿名）。
    std::string reg;
    // Mv 的目标路径（patch 原文，未绝对化）。
    std::string dest;
    // patch 内 1 起始行号（错误定位）。
    std::size_t line_no = 0;
};

// 一个文件 section：`[<path>#<TAG>]` 头 + 其下 ops（Rem/Mv 至多一个）。
struct FilePatch {
    std::string path;
    std::string tag;
    std::vector<Op> ops;
};

struct ParsedPatch {
    std::vector<FilePatch> files;
    std::vector<std::string> warnings;
};

struct ParseError {
    std::size_t line = 0;
    std::string message;
};

// 解析 patch 文本（文法见文件头；别名：SWAP≡PUT N.=M:、DEL≡CUT、INS.PRE N:≡PUT <N:、
// INS.POST N:≡PUT >N:、INS.HEAD:≡PUT <1:、INS.TAIL:≡PUT >$:）。
// 容错：区间分隔符宽松；体行缺 `+` 按字面收（警告）；`-old` 统一 diff 残留按 minus 行规则；
// 全裸体行统一带 `N:`/`N|` 读输出前缀时剥掉；`*** Begin/End Patch` 信封静默吞掉。
// fail closed：带 `+` 前缀的指令形状体行、apply_patch / `@@` 信封、缺 tag 的头、
// 块操作 `PUT N*:`（本实现不解析语法树）。
[[nodiscard]] std::expected<ParsedPatch, ParseError> ParsePatch(std::string_view patch);

// ---- apply ----

// 应用结果：新 LF 文本 + 新行出身表（line_origin[i] < old_line_count ⇒ 新第 i 行是旧行该
// 下标原样保留；否则是 patch 新插入的行）。seen 承接与预览编号都依据它。
struct ApplyResult {
    std::string text;
    std::size_t old_line_count = 0;
    std::vector<std::size_t> line_origin;
    // apply 期的容错提示（如 SWAP 体回声修剪），并入响应用户可见。
    std::vector<std::string> warnings;
};

// 对 LF 归一文本应用 ops（行号引用该文本）。Cut 从原文捕获到 *regs；Paste 从 *regs 取体。
// 消费区间重叠、插入点落入消费区间、寄存器为空 → 报错 all-or-nothing（*regs 不变）。
[[nodiscard]] std::expected<ApplyResult, std::string> Apply(std::string_view lf_text,
                                                            const std::vector<Op> &ops,
                                                            Registers *regs);

// ---- 预览 ----

// 模型可读的编辑预览：以新文件行号编号的 `N:text` 行（上下文 3 行；被删行 `-N:text`
// 带旧号；长新增段与窗间以 `…` 省略）。模型据此直接连编下一发编辑。
[[nodiscard]] std::string CompactPreview(std::string_view old_lf, const ApplyResult &applied);

// 从编号行文本（Read 输出 / 编辑响应 / 错误回赠行）收集行号：`N:`、`N-M:`、`*N:`。
[[nodiscard]] std::vector<std::size_t> SeenLinesFromBody(std::string_view body);

// ---- 行级差异（Recovery 用）----

// 一段未变动行：previous 的 old 起 count 行，在 current 里位于 new 起。
struct UnchangedRun {
    std::size_t old = 0;  // 1 起始
    std::size_t new_no = 0;
    std::size_t count = 0;
};

// previous → current 的未变动行段（patience diff + 等长同文段兜底），两端均升序。
[[nodiscard]] std::vector<UnchangedRun> UnchangedRuns(std::string_view previous,
                                                      std::string_view current);

// ---- 快照库 ----

// 版本出处：None = 无出处记录（不设限）；Authored = 模型刚整文件写入（全部行都「看过」，
// 之后的部分展示不得把它收窄）；Restricted = 只有 seen 里的行可被锚定。
enum class Provenance { None, Authored, Restricted };

struct Snapshot {
    std::string text;  // read_file 投影形状的全文（与编辑侧 lf_live 同形）
    std::string tag;
    Provenance provenance = Provenance::None;
    std::set<std::size_t> seen;  // 1 起始行号；仅 Restricted 时生效
    // None 版本上暂存的承接行（父版本不设限时「号与内容都未变」的全部行）：版本一旦因展示
    // 行变为 Restricted，它们一并并入——对齐 oh-my-pi 的 carried（不设限的父本全部承接）。
    std::vector<std::size_t> carried;
};

// 进程局部快照库（有界：路径数 / 每路径版本数 / 已铸造 tag 记忆数）。线程安全。
class SnapshotStore {
public:
    SnapshotStore() = default;
    static SnapshotStore &Instance();
    static std::unique_ptr<SnapshotStore> Create();
    // 当前线程绑定的会话级快照库（Host 在会话 step 期间用 Scope 设置）；无条件版本回落到 Instance。
    static SnapshotStore &Current();
    [[nodiscard]] static SnapshotStore *Active();

    class Scope {
    public:
        explicit Scope(SnapshotStore *store);
        ~Scope();
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;

    private:
        SnapshotStore *m_previous = nullptr;
    };

    // 清空（测试隔离用）。
    void Reset();

    // 仅登记「曾铸造过的 tag」（重建时保留 issued 记忆，不伪造正文版本）。
    void RememberIssued(const std::string &path, std::string_view tag);

    // Read/Grep 展示一版文件：引擎自己读盘取全文（与编辑侧同一次读取语义，无 TOCTOU），
    // seen = 真正展示过的行（Restricted）。同 tag 同内容重复记录时合并 seen；已是 Authored 的
    // 版本不被收窄。文件不可读 → nullopt。
    std::optional<std::string> Record(const std::string &path,
                                      const std::vector<std::size_t> &seen);
    // 以调用方已读到的 LF 全文登记（如 mismatch 回赠行：与本次编辑读取的是同一份内容，无时序差）。
    std::string RecordText(const std::string &path, std::string_view lf_text,
                           const std::vector<std::size_t> &seen);
    // Write 整文件写入：content 为写入的完整内容（Authored）。
    std::string RecordWritten(const std::string &path, std::string_view content);
    // 一次编辑落盘：after 取代 before。before 版本 Restricted 时，after 里「号与内容都未变」
    // 的行（origin[i] == i）且在 before.seen 内的承接为 seen；None/Authored 保持原状。
    std::string RecordEdit(const std::string &path, std::string_view before, std::string_view after,
                           const ApplyResult &origin);
    // 向某 tag 的版本并入展示过的行（编辑响应 / 错误回赠行）：Restricted 直接并入；None 变为
    // Restricted 并带上暂存的承接行；Authored 保持不设限；无该 tag 的版本则忽略。
    void RecordSeenLines(const std::string &path, const std::string &tag,
                         const std::vector<std::size_t> &lines);

    [[nodiscard]] std::optional<Snapshot> ByHash(const std::string &path,
                                                 std::string_view tag) const;
    [[nodiscard]] std::optional<Snapshot> Head(const std::string &path) const;
    // 该路径是否曾铸造过此 tag（版本可能已被淘汰）。
    [[nodiscard]] bool IssuedHash(const std::string &path, std::string_view tag) const;
    // 本会话曾铸造此 tag 的其它路径（头里的路径写错时提示）。
    [[nodiscard]] std::vector<std::string> PathsWithHash(std::string_view tag) const;
    // 文件被删除 / 移走。
    void Invalidate(const std::string &path);
    void Relocate(const std::string &from, const std::string &to);

    // 寄存器（具名跨调用；匿名由 EditPatch 每次清空）。
    [[nodiscard]] Registers Clipboard() const;
    void SetClipboard(Registers regs);

private:
    struct Impl;
    static Impl &ImplRef();
};

// ---- 编辑入口 ----

struct FileResult {
    std::string path;  // 落盘后的绝对路径（Mv 为目标）
    std::string tag;   // 编辑后内容的 tag（Rem 为空）
    std::string text;  // 该文件的模型可读响应（头 + 预览行 + 警告）
    bool changed = false;
};

struct PatchResult {
    std::vector<FileResult> files;
    std::string text;  // 各文件响应以空行相接
};

// 应用一个 hashline patch：解析 → 逐 section（绝对化路径、读文件、tag 校验 / Recovery /
// seen 守卫 / 内存应用）→ 全部通过后按序原子写 → 登记快照。任一环节失败返回模型可读的
// 错误文案且不落盘。patch 内的 `[path#TAG]` 头是路径与 tag 的唯一来源。
// `writable_roots` 非空即写围栏（Sandbox 模式）：每个真正落盘目标（重绑定后的源路径、MV
// 目标）都必须落在某个 root 之内，越界拒绝且不落盘——围栏判定在引擎侧按解析后的真实目标
// 进行，JS 侧的字面路径检查不能替代（按 tag 重绑定会改变目标）。
[[nodiscard]] std::expected<PatchResult, std::string> EditPatch(
    std::string_view patch, const std::vector<std::string> *writable_roots);
[[nodiscard]] std::expected<PatchResult, std::string> EditPatch(std::string_view patch);

}  // namespace thinking::edit
