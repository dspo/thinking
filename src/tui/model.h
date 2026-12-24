#pragma once

#include <cstddef>
#include <functional>
#include <rtxui/rtxui.hpp>
#include <string>
#include <vector>

namespace thinking::tui {

// 原型/正式 TUI 共用的纯展示行模型；所有字段都通过 Fields() 暴露给 RTXUI 模板。
struct ChatRow {
    std::string id;
    std::string
        kind;  // user / assistant / thinking / tool / tool_error / compaction / system / uncertain
    std::string who;
    std::string badge;
    std::string meta;
    std::string body;
    std::string detail;
    std::string css_class;
    bool expandable = false;
    bool expanded = false;
    bool show_body = true;
    bool show_who = true;
    bool pending_gate = false;
};

inline void Fields(const ChatRow &row, rtxui::FieldSink &out) {
    out("id", row.id);
    out("kind", row.kind);
    out("who", row.who);
    out("badge", row.badge);
    out("meta", row.meta);
    out("body", row.body);
    out("detail", row.detail);
    out("css_class", row.css_class);
    out("expandable", row.expandable);
    out("expanded", row.expanded);
    out("show_body", row.show_body);
    out("show_who", row.show_who);
    out("has_head", (row.show_who && !row.who.empty()) || !row.badge.empty() || !row.meta.empty() ||
                        row.expandable);
    out("has_badge", !row.badge.empty());
    out("has_meta", !row.meta.empty());
    out("has_detail", !row.detail.empty());
    out("expand_label", row.expanded ? "▾" : "▸");
    out("who_class", "who who-" + row.kind);
    out("is_uncertain", row.kind == "uncertain");
    out("pending_gate", row.pending_gate);
}

struct TodoRow {
    std::string id;
    std::string title;
    std::string status;
    std::string glyph;
    std::string css_class;
};

inline void Fields(const TodoRow &row, rtxui::FieldSink &out) {
    out("id", row.id);
    out("title", row.title);
    out("status", row.status);
    out("glyph", row.glyph);
    out("css_class", row.css_class);
}

struct TaskRow {
    std::string id;
    std::string label;
    std::string status;
    std::string css_class;
};

inline void Fields(const TaskRow &row, rtxui::FieldSink &out) {
    out("id", row.id);
    out("label", row.label);
    out("status", row.status);
    out("css_class", row.css_class);
}

struct ModelItem {
    std::string id;
    std::string provider;
    std::string provider_name;
    std::string name;
    std::string route_key;
    std::string context_label;
    std::string meta;
    std::string css_class;
    bool reasoning = false;
    bool free = false;
    bool has_key = true;
    bool current = false;
    std::int64_t context_window = 0;
};

inline void Fields(const ModelItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("provider", item.provider);
    out("provider_name", item.provider_name);
    out("name", item.name);
    out("route_key", item.route_key);
    out("context_label", item.context_label);
    out("meta", item.meta);
    out("css_class", item.css_class);
    out("current_mark", item.current ? "●" : " ");
    out("tags", item.meta);
    out("no_key", !item.has_key && !item.free);
}

struct SessionItem {
    std::string id;
    std::string title;
    std::string cwd;
    std::string model;
    std::string updated;
    std::string css_class;
    std::int64_t updated_at = 0;
    bool current = false;
};

inline void Fields(const SessionItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("title", item.title);
    out("cwd", item.cwd);
    out("model", item.model);
    out("updated", item.updated);
    out("css_class", item.css_class);
    out("current_mark", item.current ? "●" : " ");
}

struct CommandItem {
    std::string id;
    std::string name;
    std::string usage;
    std::string summary;
    std::string css_class;
};

inline void Fields(const CommandItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("name", item.name);
    out("usage", item.usage);
    out("summary", item.summary);
    out("css_class", item.css_class);
}

struct QueueItem {
    std::string id;
    std::string kind;
    std::string content;
    std::string css_class;
};

inline void Fields(const QueueItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("kind", item.kind);
    out("content", item.content);
    out("css_class", item.css_class);
}

struct LoginProviderRow {
    std::string id;
    std::string label;
    std::string status;
    std::string css_class;
};

inline void Fields(const LoginProviderRow &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("label", item.label);
    out("status", item.status);
    out("css_class", item.css_class);
}

struct InspectListItem {
    std::string id;
    std::string text;
    std::string css_class;
};

inline void Fields(const InspectListItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("text", item.text);
    out("css_class", item.css_class);
}

struct HelpItem {
    std::string id;
    std::string keys;
    std::string desc;
};

inline void Fields(const HelpItem &item, rtxui::FieldSink &out) {
    out("id", item.id);
    out("keys", item.keys);
    out("desc", item.desc);
}

}  // namespace thinking::tui
