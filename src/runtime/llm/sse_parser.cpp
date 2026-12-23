#include "runtime/llm/sse_parser.h"

#include <string>

namespace thinking::runtime::llm {

void SseParser::reset() {
    m_buffer.clear();
    m_event.clear();
    m_dataLines.clear();
}

void SseParser::feed(std::string_view chunk, std::vector<SseEvent> *out) {
    m_buffer.append(chunk);
    std::size_t start = 0;
    while (true) {
        const std::size_t pos = m_buffer.find('\n', start);
        if (pos == std::string::npos) {
            m_buffer.erase(0, start);
            break;
        }
        std::string line = m_buffer.substr(start, pos - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        processLine(line, out);
        start = pos + 1;
    }
}

void SseParser::finish(std::vector<SseEvent> *out) {
    if (!m_buffer.empty()) {
        std::string line = m_buffer;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        processLine(line, out);
        m_buffer.clear();
    }
    dispatch(out);
}

void SseParser::processLine(std::string_view line, std::vector<SseEvent> *out) {
    if (line.empty()) {
        dispatch(out);
        return;
    }
    if (line.starts_with(":")) return;
    const std::size_t colon = line.find(':');
    std::string_view field = colon == std::string_view::npos ? line : line.substr(0, colon);
    std::string_view value =
        colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') value.remove_prefix(1);
    if (field == "event") {
        m_event = std::string(value);
    } else if (field == "data") {
        m_dataLines.emplace_back(value);
    }
}

void SseParser::dispatch(std::vector<SseEvent> *out) {
    if (!m_dataLines.empty()) {
        std::string data;
        for (std::size_t i = 0; i < m_dataLines.size(); ++i) {
            if (i > 0) data.push_back('\n');
            data += m_dataLines[i];
        }
        if (out != nullptr) {
            out->push_back(SseEvent{m_event.empty() ? "message" : m_event, std::move(data)});
        }
    }
    m_event.clear();
    m_dataLines.clear();
}

}  // namespace thinking::runtime::llm
