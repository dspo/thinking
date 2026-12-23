#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace thinking::runtime::llm {

struct SseEvent {
    std::string event;
    std::string data;
};

class SseParser {
public:
    void feed(std::string_view chunk, std::vector<SseEvent> *out);
    void finish(std::vector<SseEvent> *out);
    void reset();

private:
    void processLine(std::string_view line, std::vector<SseEvent> *out);
    void dispatch(std::vector<SseEvent> *out);
    std::string m_buffer;
    std::string m_event;
    std::vector<std::string> m_dataLines;
};

}  // namespace thinking::runtime::llm
