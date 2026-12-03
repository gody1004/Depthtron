/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "Engine/DepthtronNkParser.h"

#include <charconv>
#include <initializer_list>
#include <istream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace DepthtronNk {
namespace {

constexpr std::size_t MaxScriptBytes = 64 * 1024 * 1024;
constexpr std::size_t MaxNodeInputs = 256;

enum class WordType { Bare, Braced, Quoted, Bracketed };

struct Word
{
    WordType type;
    std::string_view text;
    std::size_t offset;
    std::size_t line;
};

using Command = std::vector<Word>;

std::string atLine(std::size_t line, const std::string& message)
{
    return std::to_string(line) + "줄에서 " + message;
}

[[noreturn]] void fail(std::size_t line, const std::string& message)
{
    throw std::runtime_error(atLine(line, message));
}

bool horizontalSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

bool boundary(char c)
{
    return horizontalSpace(c) || c == '\n' || c == ';';
}

bool isOneOf(std::string_view value, std::initializer_list<std::string_view> choices)
{
    for (const auto candidate : choices) {
        if (value == candidate) {
            return true;
        }
    }
    return false;
}

bool identifier(std::string_view name)
{
    if (name.empty()) {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == ':' || c == '.')) {
            return false;
        }
    }
    return true;
}

std::string_view trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

class CommandReader
{
public:
    explicit CommandReader(std::string_view text, std::size_t line = 1)
        : _text(text), _line(line)
    {
    }

    Command next()
    {
        Command command;
        while (_position < _text.size()) {
            const char c = _text[_position];
            if (horizontalSpace(c)) {
                advance();
            } else if (c == '\\' && isContinuation()) {
                advanceEscape();
            } else if (c == '\n' || c == ';') {
                advance();
                if (!command.empty()) {
                    break;
                }
            } else if (c == '#' && command.empty()) {
                while (_position < _text.size() && _text[_position] != '\n') {
                    if (_text[_position] == '\\' && isContinuation()) {
                        advanceEscape();
                    } else {
                        advance();
                    }
                }
            } else {
                command.push_back(readWord());
            }
        }
        return command;
    }

    std::string_view value(const Command& command) const
    {
        if (command.size() < 2) {
            return {};
        }
        const Word& first = command[1];
        const Word& last = command.back();
        if (command.size() == 2 &&
            (first.type == WordType::Braced || first.type == WordType::Quoted)) {
            return first.text.substr(1, first.text.size() - 2);
        }
        return _text.substr(first.offset, last.offset - first.offset + last.text.size());
    }

private:
    void advance()
    {
        if (_text[_position++] == '\n') {
            ++_line;
        }
    }

    bool isContinuation() const
    {
        return _text.substr(_position, 2) == "\\\n" || _text.substr(_position, 3) == "\\\r\n";
    }

    void advanceEscape()
    {
        const bool continuation = isContinuation();
        advance();
        if (_position < _text.size()) {
            if (continuation && _text[_position] == '\r') {
                advance();
            }
            advance();
            if (continuation) {
                while (_position < _text.size() && horizontalSpace(_text[_position])) {
                    advance();
                }
            }
        }
    }

    void readBraces()
    {
        const std::size_t line = _line;
        int depth = 0;
        while (_position < _text.size()) {
            const char c = _text[_position];
            if (c == '\\') {
                advanceEscape();
                continue;
            }
            advance();
            if (c == '{') {
                ++depth;
            } else if (c == '}' && --depth == 0) {
                return;
            }
        }
        fail(line, "중괄호가 닫히지 않았습니다.");
    }

    void readDelimited(char close, unsigned depth)
    {
        const std::size_t line = _line;
        if (depth > 64) {
            fail(line, "Tcl 표현식의 중첩이 너무 깊습니다.");
        }
        advance();
        while (_position < _text.size()) {
            const char c = _text[_position];
            if (c == close) {
                advance();
                return;
            }
            if (c == '\\') {
                advanceEscape();
            } else if (c == '[') {
                readDelimited(']', depth + 1);
            } else if (close == ']' && c == '"') {
                readDelimited('"', depth + 1);
            } else if (close == ']' && c == '{') {
                readBraces();
            } else {
                advance();
            }
        }
        fail(line, "따옴표 또는 대괄호가 닫히지 않았습니다.");
    }

    Word readWord()
    {
        const std::size_t begin = _position;
        const std::size_t line = _line;
        const char first = _text[_position];
        WordType type = WordType::Bare;
        if (first == '{') {
            type = WordType::Braced;
            readBraces();
        } else if (first == '"') {
            type = WordType::Quoted;
            readDelimited('"', 1);
        } else if (first == '[') {
            type = WordType::Bracketed;
            readDelimited(']', 1);
        } else {
            while (_position < _text.size() && !boundary(_text[_position])) {
                const char c = _text[_position];
                if (c == '\\') {
                    if (isContinuation()) {
                        break;
                    }
                    advanceEscape();
                } else if (c == '[') {
                    readDelimited(']', 1);
                } else {
                    advance();
                }
            }
        }
        if (type != WordType::Bare && _position < _text.size() &&
            !boundary(_text[_position]) && !isContinuation()) {
            fail(line, "구분 기호 뒤에 잘못된 문자가 있습니다.");
        }
        return {type, _text.substr(begin, _position - begin), begin, line};
    }

    std::string_view _text;
    std::size_t _position = 0;
    std::size_t _line;
};

bool number(std::string_view text, std::size_t& value)
{
    if (text.empty()) {
        return false;
    }
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

std::string valueWithEscapes(std::string_view text)
{
    std::string value;
    value.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            switch (text[i + 1]) {
            case '\\':
            case '"':
            case ' ':
                value.push_back(text[++i]);
                continue;
            case 'n':
                value.push_back('\n');
                ++i;
                continue;
            case 'r':
                value.push_back('\r');
                ++i;
                continue;
            case 't':
                value.push_back('\t');
                ++i;
                continue;
            default:
                break;
            }
        }
        value.push_back(c);
    }
    return value;
}

Knobs readKnobs(const Word& block)
{
    const auto contents = block.text.substr(1, block.text.size() - 2);
    CommandReader reader(contents, block.line);
    Knobs knobs;
    for (Command command = reader.next(); !command.empty(); command = reader.next()) {
        const Word& key = command.front();
        if (key.type != WordType::Bare || !identifier(key.text)) {
            fail(key.line, "노드 속성 이름을 읽을 수 없습니다.");
        }
        const std::string_view value = reader.value(command);
        const bool quoted = command.size() == 2 && command[1].type == WordType::Quoted;
        knobs[std::string(key.text)] = quoted ? valueWithEscapes(value) : std::string(value);
    }
    return knobs;
}

bool containsGroup(std::string_view type)
{
    return type == "Group" || type == "LiveGroup" || type == "Gizmo";
}

bool isSource(std::string_view type)
{
    return isOneOf(type, {"Read", "DeepRead", "ReadGeo", "ReadGeo2", "Constant",
                         "CheckerBoard", "CheckerBoard2", "ColorBars", "ColorWheel",
                         "Input", "BackdropNode"});
}

std::size_t inputCount(Node& node, std::size_t line)
{
    const auto found = node.knobs.find("inputs");
    if (found == node.knobs.end()) {
        return isSource(node.type) ? 0 : 1;
    }
    const std::string_view value = trim(found->second);
    const auto plus = value.find('+');
    std::size_t primary = 0;
    std::size_t optional = 0;
    // An optional stack, typically a mask, follows the primary inputs.
    if (!number(value.substr(0, plus), primary) || primary > MaxNodeInputs ||
        (plus != std::string_view::npos &&
         (!number(value.substr(plus + 1), optional) || optional > MaxNodeInputs - primary))) {
        fail(line, "입력 수 " + found->second + "을 처리할 수 없습니다.");
    }
    if (optional != 0) {
        node.firstOptionalInput = static_cast<int>(primary);
    }
    return primary + optional;
}

bool stackReference(std::string_view word, std::size_t line, std::size_t& index)
{
    if (word.size() < 2 || word.front() != '[' || word.back() != ']') {
        return false;
    }
    CommandReader body(word.substr(1, word.size() - 2), line);
    const Command command = body.next();
    return command.size() == 2 && command[0].text == "stack" &&
           command[1].type == WordType::Bare && number(command[1].text, index) && body.next().empty();
}

int stackItem(const std::vector<int>& stack, std::size_t index)
{
    return index < stack.size() ? stack[stack.size() - 1 - index] : -1;
}

int pushValue(const Word& word, const std::vector<int>& stack,
              const std::map<std::string_view, int>& variables)
{
    if (word.text == "0") {
        return -1;
    }
    std::size_t index = 0;
    if (stackReference(word.text, word.line, index)) {
        return stackItem(stack, index);
    }
    if (word.type == WordType::Bare && word.text.front() == '$') {
        std::string_view name = word.text.substr(1);
        if (name.size() >= 2 && name.front() == '{' && name.back() == '}') {
            name = name.substr(1, name.size() - 2);
        }
        const auto found = variables.find(name);
        if (found != variables.end()) {
            return found->second;
        }
        fail(word.line, "노드 스택 변수 " + std::string(name) + "을 찾을 수 없습니다.");
    }
    fail(word.line, "지원하지 않는 push 표현식이 있습니다.");
}

void readInputs(Node& node, std::vector<int>& stack, std::size_t line)
{
    const std::size_t count = inputCount(node, line);
    node.inputs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        node.inputs.push_back(stackItem(stack, 0));
        if (!stack.empty()) {
            stack.pop_back();
        }
    }
}

bool isScriptCommand(std::string_view verb)
{
    // Braced Tcl/Python statements resemble nodes but cannot affect this graph.
    return isOneOf(verb, {"after", "apply", "catch", "eval", "exec", "expr", "for", "foreach",
                          "if", "load", "namespace", "open", "proc", "python", "return", "source",
                          "subst", "switch", "uplevel", "while"});
}

std::string readText(std::istream& input)
{
    std::string text;
    char chunk[4096];
    while (input.read(chunk, sizeof(chunk)) || input.gcount() > 0) {
        const auto size = static_cast<std::size_t>(input.gcount());
        if (size > MaxScriptBytes - text.size()) {
            throw std::runtime_error("Nuke 스크립트가 불러오기 제한인 64 MiB를 넘습니다.");
        }
        text.append(chunk, size);
    }
    if (input.bad() || !input.eof()) {
        throw std::runtime_error("Nuke 스크립트를 읽을 수 없습니다.");
    }
    if (text.find('\0') != std::string::npos) {
        throw std::runtime_error("Nuke 스크립트는 텍스트 파일이어야 합니다.");
    }
    return text;
}

} // namespace

Script parse(std::istream& input)
{
    const std::string contents = readText(input);
    std::string_view text(contents);
    if (text.substr(0, 3) == "\xef\xbb\xbf") {
        text.remove_prefix(3);
    }
    CommandReader reader(text);
    Script output;
    std::vector<int> stack;
    std::map<std::string_view, int> variables;
    std::size_t groupDepth = 0;
    bool rootSeen = false;

    for (Command command = reader.next(); !command.empty(); command = reader.next()) {
        const Word& verb = command.front();
        if (verb.text == "end_group") {
            if (groupDepth == 0 || command.size() != 1) {
                fail(verb.line, "짝이 맞지 않는 end_group이 있습니다.");
            }
            --groupDepth;
            continue;
        }
        const bool nodeBlock = command.size() == 2 && verb.type == WordType::Bare &&
                               identifier(verb.text) && command[1].type == WordType::Braced;
        if (groupDepth != 0) {
            if (nodeBlock && containsGroup(verb.text)) {
                ++groupDepth;
            }
            continue;
        }
        if (isOneOf(verb.text, {"version", "add_layer", "define_window_layout_xml", "LiveGroupInfo"})) {
            continue;
        }
        if (verb.text == "set") {
            std::size_t index = 0;
            if (command.size() == 3 && command[1].type == WordType::Bare &&
                identifier(command[1].text) && stackReference(command[2].text, verb.line, index)) {
                variables[command[1].text] = stackItem(stack, index);
            } else {
                if (command.size() > 1) {
                    variables.erase(command[1].text);
                }
                output.warnings.push_back(atLine(verb.line, "스택 참조가 아닌 set 명령을 건너뛰었습니다."));
            }
            continue;
        }
        if (verb.text == "push") {
            if (command.size() != 2) {
                fail(verb.line, "push에 노드 참조가 하나 필요합니다.");
            }
            stack.push_back(pushValue(command[1], stack, variables));
            continue;
        }
        if (verb.text == "clone") {
            if (command.size() != 3 || command[2].type != WordType::Braced) {
                fail(verb.line, "clone에 노드 참조와 속성이 필요합니다.");
            }
            const int source = pushValue(command[1], stack, variables);
            if (source < 0 || containsGroup(output.nodes[source].type)) {
                fail(verb.line, "이 clone의 원본 노드를 복제할 수 없습니다.");
            }
            const Node& original = output.nodes[source];
            Node node{original.type, original.knobs, {}};
            node.knobs.erase("name");
            for (auto& knob : readKnobs(command[2])) {
                node.knobs.insert_or_assign(knob.first, std::move(knob.second));
            }
            readInputs(node, stack, verb.line);
            stack.push_back(static_cast<int>(output.nodes.size()));
            output.nodes.push_back(std::move(node));
            output.warnings.push_back(atLine(verb.line, "clone을 독립 노드로 가져왔습니다."));
            continue;
        }
        if (!nodeBlock || isScriptCommand(verb.text)) {
            if (verb.text == "Root" ||
                (verb.text.front() >= 'A' && verb.text.front() <= 'Z')) {
                fail(verb.line, "노드 선언을 읽을 수 없습니다.");
            }
            output.warnings.push_back(atLine(verb.line, std::string(verb.text) + " 명령을 건너뛰었습니다."));
            continue;
        }

        Knobs knobs = readKnobs(command[1]);
        if (verb.text == "Root") {
            if (rootSeen || !output.nodes.empty()) {
                fail(verb.line, "Root는 다른 노드보다 먼저 한 번만 선언할 수 있습니다.");
            }
            output.root = std::move(knobs);
            rootSeen = true;
            continue;
        }
        Node node{std::string(verb.text), std::move(knobs), {}};
        readInputs(node, stack, verb.line);
        if (containsGroup(node.type)) {
            output.warnings.push_back(atLine(verb.line, node.type + " 내부의 노드를 건너뛰었습니다."));
            ++groupDepth;
        }
        stack.push_back(static_cast<int>(output.nodes.size()));
        output.nodes.push_back(std::move(node));
    }
    if (groupDepth != 0) {
        throw std::runtime_error("Nuke 그룹이 닫히지 않았습니다.");
    }
    if (!rootSeen && output.nodes.empty()) {
        throw std::runtime_error("Nuke 프로젝트 또는 노드 선언을 찾을 수 없습니다.");
    }
    return output;
}

} // namespace DepthtronNk
