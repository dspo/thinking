// hashline Edit 机制单测（headless，对齐 oh-my-pi hashline）：
//   Tag 指纹确定性 + 归一不变量；ParsePatch（PUT/CUT/gap/MV/REM + 别名 + 寄存器；fail closed：
//   `+PUT` 字面指令行 / `@@` / apply_patch 信封 / 裸区间头 / 缺 tag 头 / 无体 op 带体；
//   容错：`N:` 前缀剥离 / `-old` 行 / 空 PUT→CUT / 同路径合并）；Apply（回前向、重叠/吞没拒绝、
//   寄存器 CUT→PUT 跨 section、具名寄存器跨调用、匿名寄存器单次）；UnchangedRuns/Relocate；
//   EditPatch 端到端：seen 守卫（unseen 拒绝 + 回赠 + 原样重试成功）、seen 承接、Authored 不收窄、
//   stale Recovery（外部追加零偏移 / 会话内平移重映射 / 目标行被改 → mismatch 回赠现 tag）、
//   未知 tag 回赠、路径按 tag 重绑定、MV/REM、多 section all-or-nothing、no-op、CRLF+BOM 保持。
#include "runtime/textfile/hashline.h"

#include <unistd.h>  // mkdtemp

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using thinking::edit::Apply;
using thinking::edit::ApplyResult;
using thinking::edit::CompactPreview;
using thinking::edit::EditPatch;
using thinking::edit::FilePatch;
using thinking::edit::Gap;
using thinking::edit::Op;
using thinking::edit::ParsedPatch;
using thinking::edit::ParsePatch;
using thinking::edit::Persist;
using thinking::edit::Provenance;
using thinking::edit::SeenLinesFromBody;
using thinking::edit::SnapshotStore;
using thinking::edit::Tag;
using thinking::edit::TagOfRawFile;
using thinking::edit::UnchangedRuns;

static int g_fail = 0;
static void Check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string MakeTempDir() {
    std::string tmpl = (fs::temp_directory_path() / "hashline-test-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const char *d = ::mkdtemp(buf.data());
    return d != nullptr ? std::string(d) : std::string();
}

static std::string ReadRaw(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

static void WriteRaw(const std::string &path, std::string_view content) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

static bool IsSixUpperHex(const std::string &s) {
    return s.size() == 6 && std::ranges::all_of(s, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
           });
}

// 构造一个行 op（测试夹具）。
static Op Span(const thinking::edit::Op::Kind kind, const std::size_t a, const std::size_t b) {
    Op op;
    op.kind = kind;
    op.span = true;
    op.start = a;
    op.end = b;
    return op;
}

int main() {
    std::string dir = MakeTempDir();
    if (dir.empty()) {
        std::printf("FAIL hashline.tempdir\n");
        return 1;
    }
    dir = fs::canonical(dir)
              .string();  // 与 EditPatch 的 weakly_canonical 键一致（/tmp → /private/tmp）
    SnapshotStore &store = SnapshotStore::Instance();
    store.Reset();
    const std::string a = dir + "/a.txt";
    const std::string b = dir + "/b.txt";
    const std::string c = dir + "/c.txt";

    // ---- Tag：确定性 / 形状 / 归一不变量 ----
    const std::string t1 = Tag("fn main() {\n    println!(\"hi\");\n}\n");
    Check(IsSixUpperHex(t1), "hashline.tag.six_upper_hex");
    Check(t1 == Tag("fn main() {\n    println!(\"hi\");\n}\n"), "hashline.tag.deterministic");
    Check(t1 == Tag("fn main() {   \n    println!(\"hi\");\t\n}\n"),
          "hashline.tag.trailing_ws_stable");
    Check(Tag("a\nb\nc\n") == Tag("a\r\nb\r\nc\r\n"), "hashline.tag.crlf_stable");
    Check(Tag("fn main() {}\n") != Tag("fn other() {}\n"), "hashline.tag.content_differs");
    Check(Tag("") == Tag("\n"), "hashline.tag.empty_vs_newline");
    Check(Tag("a\nb") == Tag("a\nb\n"), "hashline.tag.terminator_insensitive");
    Check(TagOfRawFile("a\nb\n\n") == Tag("a\nb\n\n") && TagOfRawFile("a\rb\n") == Tag("a\nb\n"),
          "hashline.tag.raw_matches_normalized");
    Check(Tag("hello") == Tag("hello"), "hashline.tag.no_newline_stable");

    // ---- Persist：行尾风格 / BOM 还原（结尾换行属内容，不补不删） ----
    Check(Persist("a\nb\n", false, false) == "a\nb\n", "hashline.persist.lf_trailing");
    Check(Persist("a\nb\n", true, false) == "a\r\nb\r\n", "hashline.persist.crlf_trailing");
    Check(Persist("a\nb", false, false) == "a\nb", "hashline.persist.no_trailing");
    Check(Persist("", false, false).empty(), "hashline.persist.empty");
    Check(Persist("x", false, true) == "\xEF\xBB\xBFx", "hashline.persist.bom");

    // ---- ParsePatch：oh-my-pi 文法 + 别名 + 寄存器 ----
    {
        auto p = ParsePatch(
            "[/x/a.txt#A1B2C3]\nPUT 3.=4:\n+x\n+y\nPUT <1:\n+head\nPUT >7:\n+after\n"
            "CUT 10.=12 @fn\nPUT 20.=20 @fn\nPUT >$:\n+tail\n");
        Check(p.has_value() && p->files.size() == 1 && p->files[0].path == "/x/a.txt" &&
                  p->files[0].tag == "A1B2C3" && p->files[0].ops.size() == 6,
              "hashline.parse.omp_grammar");
        if (p && p->files[0].ops.size() == 6) {
            const auto &ops = p->files[0].ops;
            Check(ops[0].kind == Op::Kind::Put && ops[0].span && ops[0].start == 3 &&
                      ops[0].end == 4 && ops[0].body == std::vector<std::string>{"x", "y"},
                  "hashline.parse.put_span_body");
            Check(ops[1].kind == Op::Kind::Put && !ops[1].span && ops[1].gap == Gap::Before &&
                      ops[1].anchor == 1 && ops[1].body == std::vector<std::string>{"head"},
                  "hashline.parse.put_gap_before");
            Check(ops[2].gap == Gap::After && ops[2].anchor == 7, "hashline.parse.put_gap_after");
            Check(ops[3].kind == Op::Kind::Cut && ops[3].start == 10 && ops[3].end == 12 &&
                      ops[3].reg == "fn",
                  "hashline.parse.cut_named");
            Check(ops[4].kind == Op::Kind::Paste && ops[4].span && ops[4].start == 20 &&
                      ops[4].reg == "fn" && ops[4].body.empty(),
                  "hashline.parse.paste_span_named");
            Check(ops[5].gap == Gap::Tail && ops[5].body == std::vector<std::string>{"tail"},
                  "hashline.parse.put_tail");
        }
        auto al = ParsePatch(
            "[/x/a.txt#A1B2C3]\nSWAP 1.=2:\n+s\nDEL 5.=6\nINS.PRE 3:\n+p\n"
            "INS.POST 4:\n+q\nINS.HEAD:\n+h\nINS.TAIL:\n+t\n");
        Check(al.has_value() && al->files[0].ops.size() == 6 &&
                  al->files[0].ops[0].kind == Op::Kind::Put && al->files[0].ops[0].span &&
                  al->files[0].ops[1].kind == Op::Kind::Cut &&
                  al->files[0].ops[2].gap == Gap::Before && al->files[0].ops[3].gap == Gap::After &&
                  al->files[0].ops[4].gap == Gap::Head && al->files[0].ops[5].gap == Gap::Tail,
              "hashline.parse.legacy_aliases");
        auto mv = ParsePatch("[/x/a.txt#a1b2c3]\nPUT 1.=1:\n+z\nMV /x/moved.txt\n");
        Check(mv.has_value() && mv->files[0].tag == "A1B2C3" && mv->files[0].ops.size() == 2 &&
                  mv->files[0].ops[1].kind == Op::Kind::Mv &&
                  mv->files[0].ops[1].dest == "/x/moved.txt",
              "hashline.parse.mv_lowercase_tag");
        auto rem = ParsePatch("*** Begin Patch\n[/x/a.txt#A1B2C3]\nREM\n*** End Patch\n");
        Check(rem.has_value() && rem->files[0].ops.size() == 1 &&
                  rem->files[0].ops[0].kind == Op::Kind::Rem,
              "hashline.parse.rem_envelope");
        auto anon = ParsePatch("[/x/a.txt#A1B2C3]\nCUT 1.=2\nPUT >5\n");
        Check(anon.has_value() && anon->files[0].ops[1].kind == Op::Kind::Paste &&
                  anon->files[0].ops[1].gap == Gap::After && anon->files[0].ops[1].reg.empty(),
              "hashline.parse.anonymous_gap_paste");
        auto env = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n[b]\n");
        Check(!env, "hashline.parse.second_header_missing_tag_rejected");
        auto noColon = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 3.=5\n");
        Check(!noColon && noColon.error().message.contains("needs either"),
              "hashline.parse.span_put_needs_colon_or_register");
        auto blk = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 3*:\n+x\n");
        Check(!blk && blk.error().message.contains("block ops"),
              "hashline.parse.block_op_rejected");
    }

    // ---- ParsePatch：fail closed ----
    {
        auto lit = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=2:\n+x\n+PUT 3.=3:\n+y\n");
        Check(!lit && lit.error().line == 4 && lit.error().message.contains("never `+`-prefixed"),
              "hashline.parse.plus_prefixed_op_rejected");
        auto esc = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+\\PUT 3.=3:\n");
        Check(esc.has_value() && esc->files[0].ops[0].body == std::vector<std::string>{"PUT 3.=3:"},
              "hashline.parse.plus_prefixed_op_escape");
        auto at = ParsePatch("[/x/a.txt#A1B2C3]\n@@ -1,3 +1,4 @@\n");
        Check(!at && at.error().message.contains("unified-diff hunk header"),
              "hashline.parse.at_header_rejected");
        auto ap = ParsePatch("[/x/a.txt#A1B2C3]\n*** Update File: a.txt\n");
        Check(!ap && ap.error().message.contains("apply_patch envelope"),
              "hashline.parse.apply_patch_rejected");
        auto bare = ParsePatch("[/x/a.txt#A1B2C3]\n3.=4:\n+x\n");
        Check(!bare && bare.error().message.contains("missing its verb"),
              "hashline.parse.bare_range_header_rejected");
        auto bodyless = ParsePatch("[/x/a.txt#A1B2C3]\nCUT 1.=2\n+x\n");
        Check(!bodyless && bodyless.error().message.contains("takes no body"),
              "hashline.parse.cut_with_body_rejected");
        auto remBody = ParsePatch("[/x/a.txt#A1B2C3]\nREM\n+x\n");
        Check(!remBody, "hashline.parse.rem_with_body_rejected");
        auto noSection = ParsePatch("PUT 1.=1:\n+x\n");
        Check(!noSection && noSection.error().message.contains("before any"),
              "hashline.parse.op_before_section_rejected");
        auto bareNum = ParsePatch("[/x/a.txt#A1B2C3]\n7\n");
        Check(!bareNum && bareNum.error().message.contains("bare line number"),
              "hashline.parse.bare_line_number_rejected");
    }

    // ---- ParsePatch：容错 ----
    {
        auto snap = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=2:\n+1:alpha\n+2:beta\n");
        Check(snap.has_value() &&
                  snap->files[0].ops[0].body == std::vector<std::string>{"alpha", "beta"} &&
                  !snap->warnings.empty(),
              "hashline.parse.snapshot_prefix_stripped");
        auto minus = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n-    old\n+    new\n");
        Check(
            minus.has_value() && minus->files[0].ops[0].body == std::vector<std::string>{"    new"},
            "hashline.parse.diff_old_rows_discarded");
        auto bullet = ParsePatch("[/x/a.txt#A1B2C3]\nPUT >1:\n+- item\n+- nested\n");
        Check(bullet.has_value() &&
                  bullet->files[0].ops[0].body == std::vector<std::string>{"- item", "- nested"},
              "hashline.parse.markdown_bullets_kept");
        auto emptyPut = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 2.=3:\n");
        Check(emptyPut.has_value() && emptyPut->files[0].ops[0].kind == Op::Kind::Cut &&
                  !emptyPut->warnings.empty(),
              "hashline.parse.empty_put_becomes_cut");
        auto merge =
            ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n[/x/a.txt#A1B2C3]\nPUT 2.=2:\n+b\n");
        Check(merge.has_value() && merge->files.size() == 1 && merge->files[0].ops.size() == 2,
              "hashline.parse.same_path_same_tag_merged");
        auto two =
            ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n[/x/a.txt#D4E5F6]\nPUT 2.=2:\n+b\n");
        Check(!two && two.error().message.contains("different tags"),
              "hashline.parse.same_path_two_tags_rejected");
        auto multi =
            ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n[/x/b.txt#D4E5F6]\nPUT 1.=1:\n+b\n");
        Check(multi.has_value() && multi->files.size() == 2, "hashline.parse.multi_file_sections");
        auto blank = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n\n+b\n");
        Check(blank.has_value() &&
                  blank->files[0].ops[0].body == std::vector<std::string>{"a", "", "b"},
              "hashline.parse.interior_blank_row_kept");
    }

    // ---- Apply：回前向 / 重叠 / 吞没 / 回声修剪 / 寄存器 ----
    {
        std::vector<Op> ops;
        Op put;
        put.kind = Op::Kind::Put;
        put.span = true;
        put.start = 2;
        put.end = 2;
        put.body = {"L2a", "L2b"};
        ops.push_back(put);
        ops.push_back(Span(Op::Kind::Cut, 4, 4));
        Op gap;
        gap.kind = Op::Kind::Put;
        gap.gap = Gap::After;
        gap.anchor = 5;
        gap.body = {"L5a"};
        ops.push_back(gap);
        auto ap = Apply("l1\nl2\nl3\nl4\nl5\n", ops, nullptr);
        Check(ap.has_value() && ap->text == "l1\nL2a\nL2b\nl3\nl5\nL5a\n" &&
                  ap->old_line_count == 5 &&
                  ap->line_origin == std::vector<std::size_t>({0, 6, 7, 2, 4, 5}),
              "hashline.apply.back_to_front_original_numbers");
        auto ov = Apply("a\nb\n", {Span(Op::Kind::Cut, 1, 2), Span(Op::Kind::Cut, 2, 2)}, nullptr);
        Check(!ov && ov.error().contains("overlaps"), "hashline.apply.overlap_rejected");
        std::vector<Op> sw;
        Op swp;
        swp.kind = Op::Kind::Put;
        swp.span = true;
        swp.start = 2;
        swp.end = 2;
        swp.body = {"x"};
        sw.push_back(swp);
        Op ins;
        ins.kind = Op::Kind::Put;
        ins.gap = Gap::Before;
        ins.anchor = 2;
        ins.body = {"y"};
        sw.push_back(ins);
        auto swd = Apply("a\nb\nc\n", sw, nullptr);
        Check(!swd && swd.error().contains("swallowed"),
              "hashline.apply.gap_inside_range_rejected");
        std::vector<Op> echo;
        Op e;
        e.kind = Op::Kind::Put;
        e.span = true;
        e.start = 2;
        e.end = 2;
        e.body = {"a", "B", "c"};  // 回声上下文 a / c
        echo.push_back(e);
        auto eb = Apply("a\nb\nc\n", echo, nullptr);
        Check(eb.has_value() && eb->text == "a\nB\nc\n", "hashline.apply.echo_trimmed");
        std::vector<Op> oob;
        oob.push_back(Span(Op::Kind::Cut, 1, 9));
        auto ob = Apply("a\nb\n", oob, nullptr);
        Check(!ob && ob.error().contains("out of bounds"), "hashline.apply.out_of_bounds_rejected");
    }
    {
        // CUT → PUT @fn 跨 section；匿名寄存器单次 patch；具名跨调用。
        thinking::edit::Registers regs;
        std::vector<Op> ops;
        ops.push_back(Span(Op::Kind::Cut, 1, 2));
        ops.back().reg = "fn";
        auto cut = Apply("f1\nf2\nrest\n", ops, &regs);
        Check(cut.has_value() && cut->text == "rest\n" &&
                  regs["fn"] == std::vector<std::string>({"f1", "f2"}),
              "hashline.apply.cut_captures_register");
        std::vector<Op> paste;
        Op p;
        p.kind = Op::Kind::Paste;
        p.gap = Gap::Head;
        p.reg = "fn";
        paste.push_back(p);
        auto pa = Apply("x\n", paste, &regs);
        Check(pa.has_value() && pa->text == "f1\nf2\nx\n", "hashline.apply.paste_register_at_head");
        std::vector<Op> empty;
        Op q;
        q.kind = Op::Kind::Paste;
        q.gap = Gap::Tail;
        q.reg = "nope";
        empty.push_back(q);
        auto er = Apply("x\n", empty, &regs);
        Check(!er && er.error().contains("register @nope is empty"),
              "hashline.apply.empty_register_rejected");
    }

    // ---- UnchangedRuns / Relocate（Recovery 的基础） ----
    {
        const auto runs = UnchangedRuns("a\nb\nc\nd\ne\nf\n", "a\nx\ny\nb\nc\nD\ne\nf\n");
        // patience：a 唯一 → 锚；b/c 唯一 → 锚；D 改写；e/f 唯一 → 锚。
        Check(runs.size() == 3 && runs[0].old == 1 && runs[0].new_no == 1 && runs[0].count == 1 &&
                  runs[1].old == 2 && runs[1].new_no == 4 && runs[1].count == 2 &&
                  runs[2].old == 5 && runs[2].new_no == 7 && runs[2].count == 2,
              "hashline.diff.unchanged_runs");
        const auto same = UnchangedRuns("a\nb\n", "a\nb\n");
        Check(same.size() == 1 && same[0].count == 2, "hashline.diff.identical_single_run");
    }

    // ---- CompactPreview / SeenLinesFromBody ----
    {
        std::vector<Op> ops;
        Op put;
        put.kind = Op::Kind::Put;
        put.span = true;
        put.start = 2;
        put.end = 2;
        put.body = {"B"};
        ops.push_back(put);
        auto ap = Apply("a\nb\nc\n", ops, nullptr);
        const std::string preview = CompactPreview("a\nb\nc\n", *ap);
        Check(preview == "1:a\n-2:b\n2:B\n3:c", "hashline.preview.new_numbering");
        Check(SeenLinesFromBody(preview) == std::vector<std::size_t>({1, 2, 3}),
              "hashline.preview.seen_from_rows");
        Check(SeenLinesFromBody("*20:x\n 22:y\n-5:z\n8-10:w\n") ==
                  std::vector<std::size_t>({20, 22, 8, 9, 10}),
              "hashline.preview.seen_marks_and_ranges");
    }

    // ---- EditPatch：seen 守卫 ----
    WriteRaw(a, "alpha\nbeta\ngamma\ndelta\nepsilon\n");
    {
        const std::string tag = store.Record(a, {1, 2}).value_or("");  // 只展示了 1-2 行
        auto unseen = EditPatch("[" + a + "#" + tag + "]\nPUT 4.=4:\n+DELTA\n");
        Check(!unseen && unseen.error().contains("never displayed") &&
                  unseen.error().contains("4:delta") &&
                  unseen.error().contains("straight retry now succeeds"),
              "hashline.edit.unseen_anchor_rejected_with_reveal");
        Check(ReadRaw(a) == "alpha\nbeta\ngamma\ndelta\nepsilon\n",
              "hashline.edit.unseen_rejection_writes_nothing");
        auto retry = EditPatch("[" + a + "#" + tag + "]\nPUT 4.=4:\n+DELTA\n");
        Check(retry.has_value() && ReadRaw(a) == "alpha\nbeta\ngamma\nDELTA\nepsilon\n",
              "hashline.edit.unseen_retry_succeeds");
        Check(retry && retry->text.starts_with("[" + a + "#") &&
                  retry->text.contains("3:gamma\n-4:delta\n4:DELTA\n5:epsilon"),
              "hashline.edit.response_rows_new_numbering");
        const std::string tag2 = retry->files[0].tag;
        // 响应行（3-5）已登记为 seen；承接：1-2 行未变动仍可见；第 3 行 gamma 现在可锚定。
        auto ok = EditPatch("[" + a + "#" + tag2 + "]\nPUT 3.=3:\n+GAMMA\n");
        Check(ok.has_value(), "hashline.edit.response_rows_count_as_seen");
    }

    // ---- Authored（Write）不设限、不被部分展示收窄 ----
    WriteRaw(b, "one\ntwo\nthree\nfour\nfive\n");
    {
        const std::string tag = store.RecordWritten(b, ReadRaw(b));
        const std::string tag2 = store.Record(b, {1}).value_or("");  // 同内容部分展示
        Check(tag2 == tag, "hashline.edit.authored_reread_same_tag");
        auto still = EditPatch("[" + b + "#" + tag2 + "]\nPUT 4.=4:\n+FOUR\n");
        Check(still.has_value(), "hashline.edit.authored_not_narrowed_by_partial_read");
        const std::string tag3 = TagOfRawFile(ReadRaw(b));
        auto anywhere = EditPatch("[" + b + "#" + tag3 + "]\nPUT 5.=5:\n+FIVE\n");
        Check(anywhere.has_value() && ReadRaw(b) == "one\ntwo\nthree\nFOUR\nFIVE\n",
              "hashline.edit.authored_unrestricted");
    }

    // ---- stale Recovery：外部追加写（零偏移） ----
    WriteRaw(c, "h1\nh2\nh3\nh4\n");
    {
        const std::string tag = store.Record(c, {1, 2, 3, 4}).value_or("");
        WriteRaw(c, "h1\nh2\nh3\nh4\nh5\n");  // 模型看不见的外部写（如 Bash 追加）
        auto rec = EditPatch("[" + c + "#" + tag + "]\nPUT 2.=2:\n+H2\n");
        Check(rec.has_value() && ReadRaw(c) == "h1\nH2\nh3\nh4\nh5\n",
              "hashline.edit.recover_external_append");
        Check(rec && rec->text.contains(
                         "Recovered from a stale file hash using a previous read snapshot"),
              "hashline.edit.recover_external_warning");
    }

    // ---- stale Recovery：会话内平移 → 行号重映射；目标行被改 → mismatch 回赠 ----
    WriteRaw(a, "alpha\nbeta\ngamma\ndelta\nepsilon\nzeta\neta\ntheta\n");
    {
        const std::string tag0 = store.Record(a, {1, 2, 3, 4, 5, 6, 7, 8}).value_or("");
        // 会话内第一刀：第 2 行换成 3 行（后面全部下移 2）。
        auto first = EditPatch("[" + a + "#" + tag0 + "]\nPUT 2.=2:\n+b1\nb2\nb3\n");
        Check(first.has_value(), "hashline.edit.session_first_edit");
        // 用过期 tag0 编辑第 6 行（现第 8 行）：目标行未变 → 重映射。
        auto remap = EditPatch("[" + a + "#" + tag0 + "]\nPUT 6.=6:\n+ZETA\n");
        Check(remap.has_value() && ReadRaw(a).contains("ZETA\neta\ntheta\n") &&
                  remap->text.contains("remapping stale line anchors"),
              "hashline.edit.recover_remap_shifted_anchor");
        // 用过期 tag0 编辑第 2 行（已被改写）→ 拒绝 + 回赠现 tag 与行。
        auto rej = EditPatch("[" + a + "#" + tag0 + "]\nPUT 2.=2:\n+X\n");
        Check(!rej && rej.error().contains("file changed between read and edit") &&
                  rej.error().contains("Changed since #") &&
                  rej.error().contains("nearest current row 2"),
              "hashline.edit.mismatch_changed_anchor");
        Check(!rej && rej.error().contains("resend the edit under #"),
              "hashline.edit.mismatch_offers_resend");
        // 回赠行已登记为 seen：换现 tag 原样重发即可成功（无需 Read）。
        const std::string current = TagOfRawFile(ReadRaw(a));
        Check(!rej && rej.error().contains("#" + current),
              "hashline.edit.mismatch_shows_current_tag");
        auto resend = EditPatch("[" + a + "#" + current + "]\nPUT 2.=2:\n+X\n");
        Check(resend.has_value() && ReadRaw(a).starts_with("alpha\nX\n"),
              "hashline.edit.mismatch_resend_succeeds");
        (void)tag0;
    }

    // ---- 未知 tag → 回赠现 tag + 行 ----
    {
        auto unk = EditPatch("[" + b + "#000000]\nPUT 2.=2:\n+TWO\n");
        const std::string cur = TagOfRawFile(ReadRaw(b));
        Check(!unk && unk.error().contains("hash #000000 is not from this session") &&
                  unk.error().contains("#" + cur) && unk.error().contains("2:two"),
              "hashline.edit.unknown_tag_rejected_with_rows");
        auto resend = EditPatch("[" + b + "#" + cur + "]\nPUT 2.=2:\n+TWO\n");
        Check(resend.has_value() && ReadRaw(b).contains("one\nTWO\n"),
              "hashline.edit.unknown_tag_resend_succeeds");
    }

    // ---- 路径按 tag 重绑定（头里路径写错） ----
    {
        const std::string tag = store.Record(c, {1, 2, 3}).value_or("");
        auto wrong = EditPatch("[" + dir + "/elsewhere/c.txt#" + tag + "]\nPUT 1.=1:\n+H1\n");
        Check(wrong.has_value() && ReadRaw(c) == "H1\nH2\nh3\nh4\nh5\n",
              "hashline.edit.path_recovered_from_tag");
    }

    // ---- MV / REM / 多 section all-or-nothing / no-op ----
    WriteRaw(c, "m1\nm2\n");
    {
        const std::string tag = store.Record(c, {1, 2}).value_or("");
        const std::string moved = dir + "/sub/moved.txt";
        auto mv = EditPatch("[" + c + "#" + tag + "]\nPUT 2.=2:\n+M2\nMV " + moved + "\n");
        Check(mv.has_value() && !fs::exists(c) && ReadRaw(moved) == "m1\nM2\n" &&
                  mv->text.contains("Moved to " + moved),
              "hashline.edit.mv_writes_dest_removes_src");
        const std::string mtag = TagOfRawFile(ReadRaw(moved));
        auto rem = EditPatch("[" + moved + "#" + mtag + "]\nREM\n");
        Check(rem.has_value() && !fs::exists(moved) && rem->text == "Deleted " + moved,
              "hashline.edit.rem_deletes_file");
        auto remStale = EditPatch("[" + b + "#000000]\nREM\n");
        Check(!remStale && remStale.error().contains("not from this session"),
              "hashline.edit.rem_requires_current_tag");
        // 裸 MV（无行编辑）同样以 tag 为唯一证据：过期 → 拒绝（与仅头/尾插入的宽容不同）。
        WriteRaw(c, "v1\nv2\n");
        const std::string vtag = store.Record(c, {1, 2}).value_or("");
        WriteRaw(c, "v1\nv2\nv3\n");  // 外部改动
        auto mvStale = EditPatch("[" + c + "#" + vtag + "]\nMV " + dir + "/moved-stale.txt\n");
        Check(!mvStale && fs::exists(c) && !fs::exists(dir + "/moved-stale.txt"),
              "hashline.edit.bare_mv_requires_current_tag");
    }
    {
        // 多 section：第二个失败 → 第一个也不落盘。
        WriteRaw(a, "a1\na2\n");
        WriteRaw(b, "b1\nb2\n");
        store.Record(a, {1, 2});
        store.Record(b, {1, 2});
        const std::string ta = TagOfRawFile(ReadRaw(a));
        const std::string tb = TagOfRawFile(ReadRaw(b));
        auto multi = EditPatch("[" + a + "#" + ta + "]\nPUT 1.=1:\n+A1\n[" + b + "#" + tb +
                               "]\nPUT 9.=9:\n+B\n");
        Check(!multi && ReadRaw(a) == "a1\na2\n" && ReadRaw(b) == "b1\nb2\n",
              "hashline.edit.multi_section_all_or_nothing");
        auto ok = EditPatch("[" + a + "#" + ta + "]\nPUT 1.=1:\n+A1\n[" + b + "#" + tb +
                            "]\nPUT 1.=1:\n+B1\n");
        Check(ok.has_value() && ok->files.size() == 2 && ReadRaw(a) == "A1\na2\n" &&
                  ReadRaw(b) == "B1\nb2\n" && ok->text.contains("\n\n["),
              "hashline.edit.multi_section_both_written");
        const std::string ta2 = TagOfRawFile(ReadRaw(a));
        auto noop = EditPatch("[" + a + "#" + ta2 + "]\nPUT 2.=2:\n+a2\n");
        Check(noop.has_value() && noop->text.contains("(no changes") && !noop->files[0].changed,
              "hashline.edit.noop_message");
    }

    // ---- 风格保持：CRLF + BOM + 结尾换行 ----
    {
        const std::string w = dir + "/w.txt";
        WriteRaw(w,
                 "\xEF\xBB\xBF"
                 "r1\r\nr2\r\n");
        const std::string tag = store.Record(w, {1, 2}).value_or("");
        auto e = EditPatch("[" + w + "#" + tag + "]\nPUT 2.=2:\n+R2\n");
        Check(e.has_value() && ReadRaw(w) ==
                                   "\xEF\xBB\xBF"
                                   "r1\r\nR2\r\n",
              "hashline.edit.crlf_bom_trailing_preserved");
    }

    // ---- 寄存器跨调用（具名）/ 匿名单次 ----
    {
        WriteRaw(a, "x1\nx2\nx3\n");
        WriteRaw(b, "y1\n");
        const std::string ta = store.Record(a, {1, 2, 3}).value_or("");
        const std::string tb = store.Record(b, {1}).value_or("");
        auto cutNamed = EditPatch("[" + a + "#" + ta + "]\nCUT 2.=2 @line\n");
        Check(cutNamed.has_value() && ReadRaw(a) == "x1\nx3\n",
              "hashline.edit.named_cut_across_call_setup");
        auto pasteNamed = EditPatch("[" + b + "#" + tb + "]\nPUT >1 @line\n");
        Check(pasteNamed.has_value() && ReadRaw(b) == "y1\nx2\n",
              "hashline.edit.named_register_persists_across_calls");
        WriteRaw(a, "p1\np2\np3\n");
        const std::string ta2 = store.Record(a, {1, 2, 3}).value_or("");
        auto anonCut = EditPatch("[" + a + "#" + ta2 + "]\nCUT 1.=1\n");
        Check(anonCut.has_value(), "hashline.edit.anonymous_cut");
        const std::string tb2 = TagOfRawFile(ReadRaw(b));
        auto anonPaste = EditPatch("[" + b + "#" + tb2 + "]\nPUT <1\n");
        Check(!anonPaste && anonPaste.error().contains("anonymous register") &&
                  anonPaste.error().contains("is empty"),
              "hashline.edit.anonymous_register_is_call_local");
        // 同一 patch 内的匿名移动：CUT 1 → PUT >3。
        const std::string ta3 = TagOfRawFile(ReadRaw(a));
        auto sameCall = EditPatch("[" + a + "#" + ta3 + "]\nCUT 1.=1\nPUT >2\n");
        Check(sameCall.has_value() && ReadRaw(a) == "p3\np2\n",
              "hashline.edit.anonymous_move_within_call");
    }

    // ---- review 修复面 ----
    {
        // B1：INS.HEAD 别名 + 从第 1 行起的 PUT/CUT → 吞没检测拒收（不再静默丢插入行）。
        std::vector<Op> head;
        Op h;
        h.kind = Op::Kind::Put;
        h.gap = Gap::Head;
        h.body = {"h"};
        head.push_back(h);
        Op put1;
        put1.kind = Op::Kind::Put;
        put1.span = true;
        put1.start = 1;
        put1.end = 3;
        put1.body = {"y"};
        head.push_back(put1);
        auto swallowed = Apply("l1\nl2\nl3\nl4", head, nullptr);
        Check(!swallowed && swallowed.error().contains("swallowed"),
              "hashline.review.head_insert_swallow_rejected");
        auto headOk = EditPatch("[" + a + "#" + TagOfRawFile(ReadRaw(a)) + "]\nINS.HEAD:\n+H\n");
        Check(headOk.has_value() && ReadRaw(a).starts_with("H\n"),
              "hashline.review.head_insert_alone_ok");

        // B2：写围栏按解析后的真实目标判定——重绑定不能写穿 root；basename 不同不重绑。
        WriteRaw(c, "out1\nout2\n");
        const std::string outTag = store.Record(c, {1, 2}).value_or("");
        const std::vector<std::string> roots{dir + "/root"};
        fs::create_directory(dir + "/root");
        auto escape = EditPatch("[" + dir + "/root/" + fs::path(c).filename().string() + "#" +
                                    outTag + "]\nPUT 1.=1:\n+X\n",
                                &roots);
        Check(!escape &&
                  escape.error().contains("[sandbox: file access denied under sandbox mode]") &&
                  ReadRaw(c) == "out1\nout2\n",
              "hashline.review.fence_blocks_rebound_escape");
        auto rebindOk = EditPatch("[" + dir + "/root/" + fs::path(c).filename().string() + "#" +
                                  outTag + "]\nPUT 1.=1:\n+X\n");
        Check(rebindOk.has_value() && ReadRaw(c) == "X\nout2\n",
              "hashline.review.rebind_same_basename_ok");
        WriteRaw(c, "out1\nout2\n");
        const std::string outTag2 = store.Record(c, {1, 2}).value_or("");
        auto noRebind =
            EditPatch("[" + dir + "/root/other-name.txt#" + outTag2 + "]\nPUT 1.=1:\n+X\n");
        Check(!noRebind && noRebind.error().contains("File not found") &&
                  ReadRaw(c) == "out1\nout2\n",
              "hashline.review.rebind_requires_same_basename");
        auto fenceDirect = EditPatch("[" + c + "#" + outTag2 + "]\nPUT 1.=1:\n+X\n", &roots);
        Check(!fenceDirect && fenceDirect.error().contains("sandbox: file access denied") &&
                  ReadRaw(c) == "out1\nout2\n",
              "hashline.review.fence_direct_outside_denied");
        auto fenceOk = EditPatch("[" + c + "#" + outTag2 + "]\nPUT 1.=1:\n+X\n", nullptr);
        Check(fenceOk.has_value(), "hashline.review.fence_off_without_roots");

        // W1：显式 `+N:text` 只在首行编号 == 区间起始行时才剥；时间形状内容原样保留。
        auto ts =
            ParsePatch("[/x/a.txt#A1B2C3]\nPUT 10.=12:\n+0:00 Intro\n+1:00 Setup\n+2:00 Demo\n");
        Check(ts.has_value() &&
                  ts->files[0].ops[0].body ==
                      std::vector<std::string>({"0:00 Intro", "1:00 Setup", "2:00 Demo"}),
              "hashline.review.timestamp_rows_preserved");
        auto pasted = ParsePatch("[/x/a.txt#A1B2C3]\nPUT 3.=5:\n+3:alpha\n+4:beta\n+5:gamma\n");
        Check(pasted.has_value() && pasted->files[0].ops[0].body ==
                                        std::vector<std::string>({"alpha", "beta", "gamma"}),
              "hashline.review.pasted_read_rows_stripped_at_range_start");

        // W2：以空行结尾的文件——Read 登记（read_file 形状）与编辑侧 lf_live 同形，父版本可匹配。
        WriteRaw(c, "p\nq\n\n");
        const std::string blankTag = store.Record(c, {1, 2, 3}).value_or("");  // read_file 输出形状
        auto lastLine = EditPatch("[" + c + "#" + blankTag + "]\nPUT 3.=3:\n+r\n");
        Check(lastLine.has_value() && ReadRaw(c) == "p\nq\nr\n",
              "hashline.review.trailing_blank_file_edit_last_line");
        const std::string blankTag2 = TagOfRawFile(ReadRaw(c));
        auto carry = EditPatch("[" + c + "#" + blankTag2 + "]\nPUT 1.=1:\n+P\n");
        Check(carry.has_value() && !carry->text.contains("never displayed"),
              "hashline.review.seen_carries_after_blank_file_edit");

        // W3：Recovery 后无父版本也不把未变动行收窄（承接行）。
        WriteRaw(c, "k1\nk2\nk3\nk4\nk5\n");
        const std::string kTag = store.Record(c, {1, 2, 3, 4, 5}).value_or("");
        WriteRaw(c, "k1\nk2\nk3\nk4\nk5\nk6\n");  // 外部追加
        auto kRec = EditPatch("[" + c + "#" + kTag + "]\nPUT 2.=2:\n+K2\n");
        const std::string kTag2 = TagOfRawFile(ReadRaw(c));
        auto kFar = EditPatch("[" + c + "#" + kTag2 + "]\nPUT 5.=5:\n+K5\n");  // 预览行之外、未变动
        Check(kRec.has_value() && kFar.has_value() && !kFar->text.contains("never displayed"),
              "hashline.review.unshifted_lines_carry_after_recovery");
        (void)outTag;

        // W4：两个 section 解析到同一文件 → 拒收（不丢失更新）。
        WriteRaw(b, "s1\ns2\n");
        const std::string sTag = store.Record(b, {1, 2}).value_or("");
        fs::create_symlink(b, dir + "/link.txt");  // 词法不同、解析后同一文件
        auto dup = EditPatch("[" + b + "#" + sTag + "]\nPUT 1.=1:\n+A\n[" + dir + "/link.txt#" +
                             sTag + "]\nPUT 2.=2:\n+B\n");
        Check(!dup && dup.error().contains("resolve to the same file") && ReadRaw(b) == "s1\ns2\n",
              "hashline.review.duplicate_resolved_path_rejected");
        auto merged =
            ParsePatch("[/x/a.txt#A1B2C3]\nPUT 1.=1:\n+a\n[/x/./a.txt#A1B2C3]\nPUT 2.=2:\n+b\n");
        Check(merged.has_value() && merged->files.size() == 1,
              "hashline.review.lexical_same_path_merged");

        // W5：旧 tag + 来自无 tag 现场视图的行号（顶部外部插入 2 行）→ 重映射会把本已现行的行号
        // 挪到错误的行（把 alpha three / beta four 当成 alpha one / alpha two 改掉）；体在作者所写
        // 行号处的现行内容上保留的份额远高于目标处 → 判定行号本就现行 → 走 mismatch。
        WriteRaw(c, "alpha one\nalpha two\nalpha three\nbeta four\nbeta five\nbeta six\n");
        const std::string v0 = store.Record(c, {1, 2, 3, 4, 5, 6}).value_or("");
        WriteRaw(c,
                 "header one\nheader two\nalpha one\nalpha two\nalpha three\nbeta four\nbeta "
                 "five\nbeta six\n");
        auto aimed = EditPatch("[" + c + "#" + v0 + "]\nPUT 3.=4:\n+alpha one!\n+alpha two!\n");
        Check(!aimed && aimed.error().contains("file changed between read and edit") &&
                  ReadRaw(c).contains("alpha three\nbeta four\n"),
              "hashline.review.aimed_at_authored_lines_refuses_remap");

        // W6：回声修剪不再静默——响应带说明。
        WriteRaw(c, "x\ny\nz\n");
        const std::string eTag = store.Record(c, {1, 2, 3}).value_or("");
        auto echo = EditPatch("[" + c + "#" + eTag + "]\nPUT 2.=2:\n+x\n+y\n+z\n");
        Check(echo.has_value() && echo->text.contains("Trimmed") && ReadRaw(c) == "x\ny\nz\n",
              "hashline.review.echo_trim_surfaced");

        // N1：no-op 不重写（changed=false 且内容不变）。
        const std::string eTag2 = TagOfRawFile(ReadRaw(c));
        auto noop2 = EditPatch("[" + c + "#" + eTag2 + "]\nPUT 2.=2:\n+y\n");
        Check(noop2.has_value() && !noop2->files[0].changed && ReadRaw(c) == "x\ny\nz\n",
              "hashline.review.noop_not_written");

        // N5：tag 与本路径内容一致、但本路径从未铸造过 → 头多半指错文件。
        WriteRaw(b, "x\ny\nz\n");
        auto wrongFile = EditPatch("[" + b + "#" + eTag2 + "]\nPUT 2.=2:\n+Y\n");
        Check(!wrongFile && wrongFile.error().contains("names the wrong file") &&
                  ReadRaw(b) == "x\ny\nz\n",
              "hashline.review.tag_from_other_file_rejected");
    }

    fs::remove_all(dir);
    std::printf("%s hashline (%d failures)\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
