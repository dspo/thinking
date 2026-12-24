#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/task/step.h"
#include "runtime/textfile/hashline.h"
#include "support/timeout.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "coding.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createSession(Host &host, const std::string &cwd, const std::string &mode,
                                 const std::string &accessMode = "full",
                                 const std::vector<std::string> &roots = {}) {
    Json::Array rootsJson;
    for (const auto &root : roots) rootsJson.emplace_back(root);
    Json args = objectOf({{"cwd", Json(cwd)},
                          {"title", Json("Coding Test")},
                          {"approvalMode", Json(mode)},
                          {"accessMode", Json(accessMode)},
                          {"writableRoots", Json(std::move(rootsJson))}});
    auto created = host.submit(CommandEnvelope{1, "createSession", std::move(args)});
    if (!created) {
        check(false, "coding.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static std::expected<Session, thinking::kernel::Error> openWritableRetry(
    const std::string &root, const std::string &sessionId) {
    SessionStore store(root);
    for (int attempt = 0; attempt < 200; ++attempt) {
        auto session = store.openWritable(sessionId);
        if (session) return session;
        if (session.error().code != "session_busy") return std::unexpected(session.error());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::unexpected(thinking::kernel::Error{"session_busy", "retry timeout"});
}

struct ToolRunResult {
    Json body = Json(nullptr);
    std::string contentText;
    bool isError = false;
    std::vector<Json> livePatches;
    bool taskDone = false;
    bool taskFailed = false;
};

static ToolRunResult runTool(Host &host, const std::string &root, const std::string &sessionId,
                             const std::string &callId, const std::string &name, const Json &args) {
    ToolRunResult result;
    std::string tid;
    {
        auto session = openWritableRetry(root, sessionId);
        if (!session) {
            check(false, "coding.open_for_task");
            return result;
        }
        const std::uint64_t seq = session->state().seq + 1;
        tid = taskId(seq, 0);
        TaskOp create;
        create.type = "create";
        create.id = tid;
        create.name = "tool";
        create.version = "0.1.0";
        create.phase = "run";
        create.checkpoint =
            objectOf({{"callId", Json(callId)}, {"name", Json(name)}, {"args", args}});
        auto created = session->commit({Op{create}});
        if (!created) {
            check(false, "coding.commit_tool_task");
            return result;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(8000);
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (events) {
            for (const auto &event : *events) {
                if (event.find("type") != nullptr && event.find("type")->isString() &&
                    event.find("type")->asString() == "live.patch") {
                    result.livePatches.push_back(event);
                }
            }
        }
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const auto taskIt = ro->state().tasks.find(tid);
        if (taskIt == ro->state().tasks.end()) continue;
        if (taskIt->second.status == "done" || taskIt->second.status == "failed") {
            result.taskDone = taskIt->second.status == "done";
            result.taskFailed = taskIt->second.status == "failed";
            for (const auto &id : ro->state().entryOrder) {
                const auto entryIt = ro->state().entries.find(id);
                if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                    continue;
                }
                const Json *toolUseId = entryIt->second.body.find("toolUseId");
                if (toolUseId != nullptr && toolUseId->isString() &&
                    toolUseId->asString() == callId) {
                    result.body = entryIt->second.body;
                }
            }
            break;
        }
    }
    if (!result.taskDone && !result.taskFailed) check(false, "coding.tool_wait_timeout");
    // 事件可能在最后一次 poll 之后、任务终态提交之前入队；终态确认后再排空一次，
    // 保证收集到全部 live.patch（避免慢速 sanitizer 下的测试竞态）。
    for (;;) {
        auto events = host.poll(128, 0);
        if (!events) break;
        if (events->empty()) break;
        for (const auto &event : *events) {
            if (event.find("type") != nullptr && event.find("type")->isString() &&
                event.find("type")->asString() == "live.patch") {
                result.livePatches.push_back(event);
            }
        }
    }
    if (result.body.isObject()) {
        const Json *isError = result.body.find("isError");
        result.isError = isError != nullptr && isError->isBool() && isError->asBool();
        const Json *content = result.body.find("content");
        if (content != nullptr) {
            if (content->isString()) {
                result.contentText = content->asString();
            } else {
                result.contentText = canonical(*content);
            }
        }
    }
    return result;
}

static Json docValue(const std::string &root, const std::string &sessionId,
                     const std::string &name) {
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (!ro) return Json(nullptr);
    const auto it = ro->state().docs.find(name);
    return it == ro->state().docs.end() ? Json(nullptr) : it->second.value;
}

static std::string firstLine(const std::string &text) {
    const std::size_t nl = text.find('\n');
    return nl == std::string::npos ? text : text.substr(0, nl);
}

static std::string tagFromHeader(const std::string &text) {
    const std::string line = firstLine(text);
    if (line.size() < 9 || line.front() != '[' || line.back() != ']') return "";
    const std::size_t hash = line.rfind('#');
    if (hash == std::string::npos) return "";
    return line.substr(hash + 1, line.size() - hash - 2);
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-coding-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    std::filesystem::create_directories(work);
    auto host = makeHost(root);
    if (!host) return 1;
    const std::string sessionId = createSession(*host, work, "auto");
    if (sessionId.empty()) return 1;

    check(thinking::kernel::writeAtomicFile(work + "/a.txt", "alpha\nbeta\ngamma\ndelta\nepsilon\n")
              .has_value(),
          "coding.setup.write_a");
    auto read1 = runTool(*host, root, sessionId, "c-read-1", "Read",
                         objectOf({{"path", Json("a.txt")}, {"limit", Json(2)}}));
    check(!read1.isError && firstLine(read1.contentText).starts_with("[" + work + "/a.txt#"),
          "coding.read.header_tag");
    check(read1.contentText.contains("1:alpha") && read1.contentText.contains("2:beta") &&
              !read1.contentText.contains("3:gamma"),
          "coding.read.limit_lines");
    const std::string tagA = tagFromHeader(read1.contentText);
    check(tagA.size() == 6, "coding.read.tag_shape");
    const Json textfile1 = docValue(root, sessionId, "textfile");
    const Json *entryA = textfile1.isObject() ? textfile1.find(work + "/a.txt") : nullptr;
    check(entryA != nullptr && entryA->isObject() && entryA->find("tag")->asString() == tagA &&
              entryA->find("provenance")->asString() == "restricted" &&
              entryA->find("seen")->asArray().size() == 2,
          "coding.read.textfile_seen_two");

    // Edit 未见行 4 → 拒绝且不落盘。
    const std::string unseenPatch = "[" + work + "/a.txt#" + tagA + "]\nPUT 4.=4:\n+DELTA\n";
    auto editRejected = runTool(*host, root, sessionId, "c-edit-1", "Edit",
                                objectOf({{"input", Json(unseenPatch)}}));
    check(editRejected.isError && editRejected.contentText.contains("Edit failed"),
          "coding.edit.unseen_rejected");
    const auto rawAfterReject = thinking::kernel::readWholeFile(work + "/a.txt");
    check(rawAfterReject && rawAfterReject->contains("delta"),
          "coding.edit.unseen_rejected_not_written");

    // 继续读取剩余行 → seen 补齐；同 tag 编辑成功。
    auto read2 =
        runTool(*host, root, sessionId, "c-read-2", "Read",
                objectOf({{"path", Json("a.txt")}, {"offset", Json(2)}, {"limit", Json(3)}}));
    check(!read2.isError && read2.contentText.contains("3:gamma") &&
              read2.contentText.contains("5:epsilon") && tagFromHeader(read2.contentText) == tagA,
          "coding.read.offset_continue_same_tag");
    auto editOk = runTool(*host, root, sessionId, "c-edit-2", "Edit",
                          objectOf({{"input", Json(unseenPatch)}}));
    const auto rawAfterEditCheck = thinking::kernel::readWholeFile(work + "/a.txt");
    check(!editOk.isError && rawAfterEditCheck && rawAfterEditCheck->contains("DELTA"),
          "coding.edit.seen_patch_applied");
    const std::string tagAfterEdit = tagFromHeader(editOk.contentText);
    check(tagAfterEdit.size() == 6 && tagAfterEdit != tagA, "coding.edit.new_tag");
    const auto rawAfterEdit = thinking::kernel::readWholeFile(work + "/a.txt");
    check(rawAfterEdit && rawAfterEdit->contains("DELTA") && !rawAfterEdit->contains("\ndelta\n"),
          "coding.edit.file_content_updated");

    // Write：Authored 登记 + Read 验证。
    auto write = runTool(*host, root, sessionId, "c-write-1", "Write",
                         objectOf({{"path", Json("out.txt")}, {"content", Json("one\ntwo\n")}}));
    check(!write.isError && firstLine(write.contentText) ==
                                "[" + work + "/out.txt#" + thinking::edit::Tag("one\ntwo\n") + "]",
          "coding.write.header_and_tag");
    const Json textfile2 = docValue(root, sessionId, "textfile");
    const Json *entryOut = textfile2.isObject() ? textfile2.find(work + "/out.txt") : nullptr;
    check(entryOut != nullptr && entryOut->isObject() &&
              entryOut->find("provenance")->asString() == "authored" &&
              entryOut->find("seen")->asArray().size() == 2,
          "coding.write.textfile_authored");
    auto readOut =
        runTool(*host, root, sessionId, "c-read-3", "Read", objectOf({{"path", Json("out.txt")}}));
    check(!readOut.isError && readOut.contentText.contains("1:one") &&
              readOut.contentText.contains("2:two") &&
              tagFromHeader(readOut.contentText) == thinking::edit::Tag("one\ntwo\n"),
          "coding.read_written_file");

    // Read 截断：2100 行文件默认截断 + offset 提示。
    std::string big;
    for (int i = 1; i <= 2100; ++i) big += "line" + std::to_string(i) + "\n";
    check(thinking::kernel::writeAtomicFile(work + "/big.txt", big).has_value(),
          "coding.setup.write_big");
    auto readBig = runTool(*host, root, sessionId, "c-read-big", "Read",
                           objectOf({{"path", Json("big.txt")}}));
    check(!readBig.isError && readBig.contentText.contains("1:line1") &&
              readBig.contentText.contains("2000:line2000") &&
              !readBig.contentText.contains("2001:line2001") &&
              readBig.contentText.contains("offset=2000"),
          "coding.read.truncated_2000_lines");

    // Ls / Glob / Grep。
    auto ls = runTool(*host, root, sessionId, "c-ls", "Ls",
                      objectOf({{"path", Json(".")}, {"long", Json(true)}}));
    check(!ls.isError && ls.contentText.contains("a.txt") && ls.contentText.contains("out.txt") &&
              ls.contentText.contains("big.txt"),
          "coding.ls.long_sorted");
    auto glob = runTool(*host, root, sessionId, "c-glob", "Glob",
                        objectOf({{"pattern", Json("*.txt")}, {"path", Json(".")}}));
    check(!glob.isError && glob.contentText.contains("a.txt") &&
              glob.contentText.contains("out.txt") && !glob.contentText.contains("sessions"),
          "coding.glob.txt");
    auto grep = runTool(*host, root, sessionId, "c-grep", "Grep",
                        objectOf({{"pattern", Json("ALPHA")},
                                  {"path", Json(".")},
                                  {"ignoreCase", Json(true)},
                                  {"glob", Json("*.txt")}}));
    check(!grep.isError && grep.contentText.contains("a.txt:1:alpha"),
          "coding.grep.ignore_case_glob");

    // `--THINKING-TODO--` 不再是虚拟路径：Read/Write 按普通文件路径处理。
    auto magicRead = runTool(*host, root, sessionId, "c-magic-1", "Read",
                             objectOf({{"path", Json("--THINKING-TODO--")}}));
    check(magicRead.isError && magicRead.contentText.starts_with("Read failed:"),
          "coding.todo.magic_path_read_is_plain_error");
    auto magicWrite =
        runTool(*host, root, sessionId, "c-magic-2", "Write",
                objectOf({{"path", Json("--THINKING-TODO--")}, {"content", Json("plain\n")}}));
    check(!magicWrite.isError && magicWrite.contentText.contains("wrote 6 bytes"),
          "coding.todo.magic_path_write_is_plain_file");
    {
        const auto plain = thinking::kernel::readWholeFile(work + "/--THINKING-TODO--");
        check(plain && *plain == "plain\n", "coding.todo.magic_path_file_created");
    }

    // todo_read：空计划 `{v:1,todos:[],groups:[]}` 的 hashline 编号行 + textfile seen。
    auto todoRead0 = runTool(*host, root, sessionId, "c-todo-0", "todo_read", Json::object());
    check(!todoRead0.isError && firstLine(todoRead0.contentText).starts_with("[todo#") &&
              firstLine(todoRead0.contentText).ends_with("]") &&
              todoRead0.contentText.contains("1:{") && todoRead0.contentText.contains("\"v\": 1") &&
              todoRead0.contentText.contains("\"todos\": []") &&
              todoRead0.contentText.contains("\"groups\": []"),
          "coding.todo.read_empty_hashline");
    const std::string todoTag0 = tagFromHeader(todoRead0.contentText);
    check(todoTag0.size() == 6, "coding.todo.read_empty_tag");
    {
        const Json textfile0 = docValue(root, sessionId, "textfile");
        const Json *todoEntry = textfile0.isObject() ? textfile0.find("todo") : nullptr;
        check(todoEntry != nullptr && todoEntry->isObject() &&
                  todoEntry->find("tag")->asString() == todoTag0 &&
                  todoEntry->find("provenance")->asString() == "restricted" &&
                  todoEntry->find("seen")->asArray().size() >= 5,
              "coding.todo.read_textfile_restricted_seen");
    }

    // todo_write：pi-harness 形状（groups → 省略 id 顺序生成、状态/note/完成记录字段）。
    const Json todoArgs = objectOf(
        {{"groups",
          arrayOf({objectOf({{"title", Json("Ship feature")},
                             {"todos", arrayOf({objectOf({{"title", Json("Step one")},
                                                          {"status", Json("in_progress")},
                                                          {"note", Json("working")}}),
                                                objectOf({{"title", Json("Step two")}})})}})})}});
    auto todoWrite = runTool(*host, root, sessionId, "c-todo-1", "todo_write", todoArgs);
    check(!todoWrite.isError && firstLine(todoWrite.contentText).starts_with("[todo#") &&
              todoWrite.contentText.contains("wrote ") && todoWrite.contentText.contains(" bytes"),
          "coding.todo.write_ok_receipt");
    const std::string todoTag1 = tagFromHeader(todoWrite.contentText);
    check(todoTag1.size() == 6 && todoTag1 != todoTag0, "coding.todo.write_new_tag");
    const Json todoDoc = docValue(root, sessionId, "todo");
    std::string groupId1;
    check(todoDoc.isObject() && todoDoc.find("v") != nullptr && todoDoc.find("v")->asInt() == 1 &&
              todoDoc.find("todos") != nullptr && todoDoc.find("todos")->isArray() &&
              todoDoc.find("todos")->asArray().empty() && todoDoc.find("groups")->isArray() &&
              todoDoc.find("groups")->asArray().size() == 1,
          "coding.todo.doc_persisted_shape");
    if (todoDoc.isObject() && todoDoc.find("groups")->isArray() &&
        !todoDoc.find("groups")->asArray().empty()) {
        const Json &g = todoDoc.find("groups")->asArray()[0];
        groupId1 = g.find("id")->asString();
        check(groupId1 == "g-1" && g.find("title")->asString() == "Ship feature" &&
                  g.find("todos")->asArray().size() == 2,
              "coding.todo.group_ids_generated");
        const Json &t1 = g.find("todos")->asArray()[0];
        const Json &t2 = g.find("todos")->asArray()[1];
        check(t1.find("id")->asString() == "t-1" && t1.find("title")->asString() == "Step one" &&
                  t1.find("status")->asString() == "in_progress" &&
                  t1.find("origin")->asString() == "agent" &&
                  t1.find("note")->asString() == "working" && t2.find("id")->asString() == "t-2" &&
                  t2.find("status")->asString() == "pending",
              "coding.todo.items_generated_and_fields");
    }
    {
        const Json textfileTodoW = docValue(root, sessionId, "textfile");
        const Json *todoEntry = textfileTodoW.isObject() ? textfileTodoW.find("todo") : nullptr;
        check(todoEntry != nullptr && todoEntry->isObject() &&
                  todoEntry->find("tag")->asString() == todoTag1 &&
                  todoEntry->find("provenance")->asString() == "authored" &&
                  !todoEntry->find("seen")->asArray().empty(),
              "coding.todo.write_textfile_authored_seen");
    }

    // todo_read 读回已写计划（编号行包含持久化内容；textfile 与 Write 同源）。
    auto todoRead1 = runTool(*host, root, sessionId, "c-todo-2", "todo_read", Json::object());
    check(!todoRead1.isError && firstLine(todoRead1.contentText).starts_with("[todo#") &&
              tagFromHeader(todoRead1.contentText) == todoTag1 &&
              todoRead1.contentText.contains("Ship feature") &&
              todoRead1.contentText.contains("Step one") &&
              todoRead1.contentText.contains("in_progress") &&
              todoRead1.contentText.contains("working"),
          "coding.todo.read_after_write");
    {
        const Json textfileTodoR = docValue(root, sessionId, "textfile");
        const Json *todoEntry = textfileTodoR.isObject() ? textfileTodoR.find("todo") : nullptr;
        check(todoEntry != nullptr && todoEntry->find("provenance")->asString() == "authored",
              "coding.todo.read_keeps_authored_provenance");
    }

    // 合并语义：已知 id 保留状态/完成记录，省略条目删除，未知条目生成 pending；已知条目标题保留。
    const Json updateArgs = objectOf(
        {{"groups",
          arrayOf({objectOf({{"id", Json(groupId1)},
                             {"title", Json("Ship feature")},
                             {"todos", arrayOf({objectOf({{"id", Json("t-1")},
                                                          {"title", Json("Step one")},
                                                          {"status", Json("done")},
                                                          {"summary", Json("did it")},
                                                          {"verification", Json("ctest")},
                                                          {"commitSubject", Json("feat: done")}}),
                                                objectOf({{"title", Json("Step three")}})})}})})}});
    auto todoUpdate = runTool(*host, root, sessionId, "c-todo-3", "todo_write", updateArgs);
    check(!todoUpdate.isError, "coding.todo.update_ok");
    const Json todoDoc2 = docValue(root, sessionId, "todo");
    if (todoDoc2.isObject() && todoDoc2.find("groups")->asArray().size() == 1) {
        const Json &g = todoDoc2.find("groups")->asArray()[0];
        check(g.find("id")->asString() == groupId1 && g.find("todos")->asArray().size() == 2,
              "coding.todo.update_group_and_omit_removed");
        const Json &t1 = g.find("todos")->asArray()[0];
        const Json &t3 = g.find("todos")->asArray()[1];
        check(t1.find("id")->asString() == "t-1" && t1.find("status")->asString() == "done" &&
                  t1.find("note")->asString() == "working" &&
                  t1.find("summary")->asString() == "did it" &&
                  t1.find("verification")->asString() == "ctest" &&
                  t1.find("commitSubject")->asString() == "feat: done" &&
                  t3.find("id")->asString() == "t-3" &&
                  t3.find("status")->asString() == "pending" &&
                  t3.find("title")->asString() == "Step three",
              "coding.todo.update_merge_completion_record");
    }
    // 已知 id 省略 status：保留完成状态/记录（pi-harness 合并语义），单 in_progress 后者生效。
    const Json preserveArgs = objectOf(
        {{"groups",
          arrayOf({objectOf(
              {{"id", Json(groupId1)},
               {"title", Json("Ship feature")},
               {"todos", arrayOf({objectOf({{"id", Json("t-1")}, {"title", Json("Renamed one")}}),
                                  objectOf({{"id", Json("t-3")},
                                            {"title", Json("Renamed three")},
                                            {"status", Json("in_progress")}}),
                                  objectOf({{"title", Json("Step four")},
                                            {"status", Json("in_progress")}})})}})})}});
    auto preserveWrite = runTool(*host, root, sessionId, "c-todo-4", "todo_write", preserveArgs);
    check(!preserveWrite.isError, "coding.todo.preserve_status_ok");
    const Json todoDoc3 = docValue(root, sessionId, "todo");
    if (todoDoc3.isObject() && todoDoc3.find("groups")->asArray().size() == 1) {
        const auto &items = todoDoc3.find("groups")->asArray()[0].find("todos")->asArray();
        std::size_t inProgress = 0;
        bool t1DonePreserved = false;
        bool knownTitlesPreserved = true;
        for (const auto &item : items) {
            if (item.find("status")->asString() == "in_progress") ++inProgress;
            const std::string id = item.find("id")->asString();
            if (id == "t-1") {
                t1DonePreserved = item.find("status")->asString() == "done" &&
                                  item.find("summary")->asString() == "did it";
                knownTitlesPreserved =
                    knownTitlesPreserved && item.find("title")->asString() == "Step one";
            }
            if (id == "t-3") {
                knownTitlesPreserved =
                    knownTitlesPreserved && item.find("title")->asString() == "Step three";
            }
        }
        check(t1DonePreserved && inProgress == 1 &&
                  items.back().find("status")->asString() == "in_progress",
              "coding.todo.single_in_progress_last_wins");
        check(knownTitlesPreserved, "coding.todo.known_item_titles_preserved");
    }

    // 非法输入整批拒绝且不改 todo 文档；旧 `{items}` 形状读成空计划。
    const std::string beforeBad = canonical(docValue(root, sessionId, "todo"));
    struct BadCase {
        const char *name;
        Json args;
    };
    const std::vector<BadCase> badCases = {
        {"coding.todo.reject_empty_title",
         objectOf({{"groups", arrayOf({objectOf({{"title", Json(" ")}})})}})},
        {"coding.todo.reject_invalid_status",
         objectOf(
             {{"groups", arrayOf({objectOf(
                             {{"id", Json(groupId1)},
                              {"title", Json("Ship feature")},
                              {"todos", arrayOf({objectOf({{"id", Json("t-1")},
                                                           {"title", Json("Step one")},
                                                           {"status", Json("doing")}})})}})})}})},
        {"coding.todo.reject_duplicate_item_id",
         objectOf({{"groups",
                    arrayOf({objectOf(
                        {{"title", Json("Dup")},
                         {"todos",
                          arrayOf({objectOf({{"id", Json("t-9")}, {"title", Json("A")}}),
                                   objectOf({{"id", Json("t-9")}, {"title", Json("B")}})})}})})}})},
        {"coding.todo.reject_duplicate_group_title",
         objectOf({{"groups",
                    arrayOf({objectOf({{"id", Json(groupId1)}, {"title", Json("Ship feature")}}),
                             objectOf({{"title", Json("Ship feature")}})})}})},
        {"coding.todo.reject_bad_structure", objectOf({{"groups", Json("nope")}})},
    };
    int badCheck = 0;
    for (const auto &bad : badCases) {
        auto rejected = runTool(*host, root, sessionId, "c-todo-bad-" + std::to_string(badCheck),
                                "todo_write", bad.args);
        check(rejected.isError && !rejected.taskFailed, bad.name);
        check(canonical(docValue(root, sessionId, "todo")) == beforeBad,
              (std::string(bad.name) + "_unchanged").c_str());
        ++badCheck;
    }

    // 旧 `{items:...}` 遗留形状 → todo_read coerce 成空计划。
    {
        auto session = openWritableRetry(root, sessionId);
        if (session) {
            const Json legacy =
                objectOf({{"items", arrayOf({objectOf({{"id", Json("old")},
                                                       {"text", Json("legacy")},
                                                       {"status", Json("todo")}})})}});
            check(session->commit({Op{thinking::kernel::DocOp{"todo", 1, legacy}}}).has_value(),
                  "coding.todo.legacy_shape_commit");
        }
    }
    auto todoReadLegacy =
        runTool(*host, root, sessionId, "c-todo-legacy", "todo_read", Json::object());
    check(!todoReadLegacy.isError && todoReadLegacy.contentText.contains("\"todos\": []") &&
              todoReadLegacy.contentText.contains("\"groups\": []") &&
              !todoReadLegacy.contentText.contains("legacy"),
          "coding.todo.legacy_shape_coerced_empty");

    // 快照出处按 session 保留：外部改动文件后，旧版本快照仍用于 Recovery（不被当前磁盘覆盖）。
    check(thinking::kernel::writeAtomicFile(work + "/snap.txt", "one\ntwo\nthree\n").has_value(),
          "coding.snapshot.setup");
    auto snapRead =
        runTool(*host, root, sessionId, "c-snap-1", "Read", objectOf({{"path", Json("snap.txt")}}));
    const std::string snapTag = tagFromHeader(snapRead.contentText);
    check(!snapRead.isError && snapTag.size() == 6, "coding.snapshot.read_tag");
    check(thinking::kernel::writeAtomicFile(work + "/snap.txt", "ONE\ntwo\nthree\n").has_value(),
          "coding.snapshot.external_modify");
    const std::string snapPatch = "[" + work + "/snap.txt#" + snapTag + "]\nPUT 3.=3:\n+THREE\n";
    auto snapEdit =
        runTool(*host, root, sessionId, "c-snap-2", "Edit", objectOf({{"input", Json(snapPatch)}}));
    check(!snapEdit.isError, "coding.snapshot.recovery_after_external_modify");
    const auto snapAfter = thinking::kernel::readWholeFile(work + "/snap.txt");
    check(snapAfter && *snapAfter == "ONE\ntwo\nTHREE\n",
          "coding.snapshot.recovery_applied_to_live_file");

    // read-image 正例（1x1 PNG 头）与反例（扩展名/头非法）。
    std::string png;
    png.append("\x89PNG\r\n\x1a\n", 8);
    png.append("\x00\x00\x00\x0dIHDR", 8);
    png.push_back('\0');
    png.push_back('\0');
    png.push_back('\0');
    png.push_back('\x01');
    png.push_back('\0');
    png.push_back('\0');
    png.push_back('\0');
    png.push_back('\x01');
    check(thinking::kernel::writeAtomicFile(work + "/pixel.png", png).has_value(),
          "coding.setup.write_png");
    check(thinking::kernel::writeAtomicFile(work + "/bad.bmp", "BM").has_value(),
          "coding.setup.write_bmp");
    check(thinking::kernel::writeAtomicFile(work + "/broken.png", "notpng").has_value(),
          "coding.setup.write_broken");
    auto imageOk = runTool(*host, root, sessionId, "c-img-1", "read-image",
                           objectOf({{"path", Json("pixel.png")}}));
    check(!imageOk.isError && imageOk.contentText.contains("\"type\":\"image\"") &&
              imageOk.contentText.contains("\"mimeType\":\"image/png\"") &&
              imageOk.contentText.contains("\"data\":"),
          "coding.image.positive_png");
    auto imageExt = runTool(*host, root, sessionId, "c-img-2", "read-image",
                            objectOf({{"path", Json("bad.bmp")}}));
    check(imageExt.isError, "coding.image.unsupported_extension");
    auto imageBad = runTool(*host, root, sessionId, "c-img-3", "read-image",
                            objectOf({{"path", Json("broken.png")}}));
    check(imageBad.isError, "coding.image.invalid_header");

    // Bash：正常输出 + live patch、超时、截断。
    auto bashOk = runTool(*host, root, sessionId, "c-bash-1", "Bash",
                          objectOf({{"command", Json("echo hello-bash")}}));
    check(!bashOk.isError && bashOk.contentText.contains("hello-bash") &&
              bashOk.contentText.contains("[exit code: 0]"),
          "coding.bash.echo_exit_code");
    bool sawLive = false;
    for (const auto &event : bashOk.livePatches) {
        const Json *deltas = event.find("deltas");
        if (deltas != nullptr && deltas->isArray()) {
            for (const auto &delta : deltas->asArray()) {
                if (delta.find("target") != nullptr &&
                    delta.find("target")->asString() == "tools.c-bash-1.output" &&
                    delta.find("append") != nullptr &&
                    delta.find("append")->asString().contains("hello-bash")) {
                    sawLive = true;
                }
            }
        }
    }
    check(sawLive, "coding.bash.live_patch_output");
    auto bashTimeout = runTool(*host, root, sessionId, "c-bash-2", "Bash",
                               objectOf({{"command", Json("sleep 2")}, {"timeoutMs", Json(60)}}));
    check(bashTimeout.isError && bashTimeout.contentText.contains("[timed out]"),
          "coding.bash.timeout");
    auto bashTrunc = runTool(*host, root, sessionId, "c-bash-3", "Bash",
                             objectOf({{"command", Json("seq 1 2500")}}));
    check(bashTrunc.contentText.contains("omitted") &&
              bashTrunc.contentText.contains("[exit code: 0]"),
          "coding.bash.output_truncated");
    check(host->shutdown().has_value(), "coding.shutdown");

    // Sandbox 围栏：写工作区外被拒且文件不落盘。
    auto sandboxHost = makeHost(root);
    if (sandboxHost) {
        const std::string sandboxSession =
            createSession(*sandboxHost, work, "auto", "sandbox", {work});
        const std::string outside = baseStr + "/outside.txt";
        std::filesystem::remove(outside);
        auto denied = runTool(*sandboxHost, root, sandboxSession, "c-fence", "Write",
                              objectOf({{"path", Json(outside)}, {"content", Json("nope")}}));
        check(denied.isError && denied.contentText.contains("denied"), "coding.fence.write_denied");
        check(!std::filesystem::exists(outside), "coding.fence.denied_not_written");
        auto allowed =
            runTool(*sandboxHost, root, sandboxSession, "c-fence-ok", "Write",
                    objectOf({{"path", Json(work + "/inside.txt")}, {"content", Json("ok")}}));
        check(!allowed.isError && std::filesystem::exists(work + "/inside.txt"),
              "coding.fence.inside_allowed");
        check(sandboxHost->shutdown().has_value(), "coding.sandbox_shutdown");
    }
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
