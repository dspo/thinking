#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "kernel/common/json.h"

namespace thinking::kernel {

struct DocRecord {
    int v = 1;
    Json value = Json::object();
};

// 文档写入编码由文档定义声明：Full 每次落完整 doc base；Delta 对已有文档做字段级差分。
enum class DocEncoding { Full, Delta };

// 内核核心文档名（v1）；扩展私有文档以 x.<ext>. 开头。
inline constexpr std::array<std::string_view, 10> kCoreDocNames = {
    "meta", "agent", "live", "inbox", "usage", "approvals", "prompt", "textfile", "routes", "todo",
};

struct DocDefinition {
    std::string_view name;
    DocEncoding encoding = DocEncoding::Delta;
};

// 核心文档定义表；新增核心文档必须在此声明编码方式。
inline constexpr std::array<DocDefinition, 10> kCoreDocDefinitions = {{
    {"meta", DocEncoding::Delta},
    {"agent", DocEncoding::Delta},
    {"live", DocEncoding::Delta},
    {"inbox", DocEncoding::Full},
    {"usage", DocEncoding::Delta},
    {"approvals", DocEncoding::Delta},
    {"prompt", DocEncoding::Delta},
    {"textfile", DocEncoding::Delta},
    {"routes", DocEncoding::Delta},
    {"todo", DocEncoding::Delta},
}};

[[nodiscard]] inline bool isCoreDocName(std::string_view name) {
    return std::ranges::any_of(kCoreDocNames,
                               [name](std::string_view candidate) { return name == candidate; });
}

// 文档定义目录：核心表 + 扩展注册声明。未声明的扩展文档默认按 Delta 编码
// （对非对象值退化为整值替换）。
class DocCatalog {
public:
    void declare(std::string_view name, DocEncoding encoding) {
        m_overrides.insert_or_assign(std::string(name), encoding);
    }

    [[nodiscard]] DocEncoding encodingOf(std::string_view name) const {
        for (const auto &definition : kCoreDocDefinitions) {
            if (definition.name == name) return definition.encoding;
        }
        const auto it = m_overrides.find(name);
        if (it != m_overrides.end()) return it->second;
        return DocEncoding::Delta;
    }

    [[nodiscard]] bool empty() const { return m_overrides.empty(); }

private:
    std::map<std::string, DocEncoding, std::less<>> m_overrides;
};

}  // namespace thinking::kernel
