#include "game/shader_dependencies.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_set>

namespace rs {
namespace {

struct IndexedFile {
    std::filesystem::path path;
    std::string relative;
    std::string name;
};

std::string Trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

bool IsWordChar(char value) {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

bool StartsWithInsensitive(std::string_view value, std::string_view prefix) {
    if (prefix.size() > value.size()) return false;
    return _strnicmp(value.data(), prefix.data(), prefix.size()) == 0;
}

bool EndsWithInsensitive(std::string_view value, std::string_view suffix) {
    if (suffix.size() > value.size()) return false;
    return _strnicmp(value.data() + value.size() - suffix.size(), suffix.data(),
                     suffix.size()) == 0;
}

bool IsShaderExtension(std::string_view value) {
    return EndsWithInsensitive(value, ".fx") ||
           EndsWithInsensitive(value, ".fxh") ||
           EndsWithInsensitive(value, ".hlsl");
}

bool IsTextureExtension(std::string_view value) {
    return EndsWithInsensitive(value, ".bmp") ||
           EndsWithInsensitive(value, ".cube") ||
           EndsWithInsensitive(value, ".dds") ||
           EndsWithInsensitive(value, ".dib") ||
           EndsWithInsensitive(value, ".exr") ||
           EndsWithInsensitive(value, ".hdr") ||
           EndsWithInsensitive(value, ".jpeg") ||
           EndsWithInsensitive(value, ".jpg") ||
           EndsWithInsensitive(value, ".ktx") ||
           EndsWithInsensitive(value, ".png") ||
           EndsWithInsensitive(value, ".tga");
}

std::string NormalizeRelative(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    if (value.empty() || value.front() == '/' || value.find(':') != std::string::npos) {
        return {};
    }
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= value.size()) {
        const auto slash = value.find('/', start);
        const auto part = value.substr(start, slash == std::string::npos
                                              ? std::string::npos
                                              : slash - start);
        if (!part.empty() && part != ".") {
            if (part == "..") {
                if (parts.empty()) return {};
                parts.pop_back();
            } else {
                parts.push_back(part);
            }
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    std::string result;
    for (const auto& part : parts) {
        if (!result.empty()) result.push_back('/');
        result += part;
    }
    return result;
}

std::string ParentRelative(std::string_view relative) {
    const auto slash = relative.find_last_of('/');
    return slash == std::string_view::npos ? std::string{} : std::string(relative.substr(0, slash));
}

std::string FileNameFromRelative(std::string_view relative) {
    const auto slash = relative.find_last_of('/');
    return slash == std::string_view::npos ? std::string(relative)
                                           : std::string(relative.substr(slash + 1));
}

int CommonParentSuffix(std::string_view left, std::string_view right) {
    const auto split = [](std::string_view value) {
        std::vector<std::string> parts;
        size_t start = 0;
        while (start <= value.size()) {
            const auto slash = value.find('/', start);
            const auto part = value.substr(start, slash == std::string_view::npos
                                                  ? std::string_view::npos
                                                  : slash - start);
            if (!part.empty()) parts.emplace_back(part);
            if (slash == std::string_view::npos) break;
            start = slash + 1;
        }
        return parts;
    };
    const auto left_parts = split(left);
    const auto right_parts = split(right);
    int count = 0;
    for (size_t i = 0; i < left_parts.size() && i < right_parts.size(); ++i) {
        if (_stricmp(left_parts[left_parts.size() - 1 - i].c_str(),
                     right_parts[right_parts.size() - 1 - i].c_str()) != 0) {
            break;
        }
        ++count;
    }
    return count;
}

std::string StripComments(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    enum class State { Code, LineComment, BlockComment, String };
    State state = State::Code;
    char quote = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char current = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : 0;
        if (state == State::Code) {
            if (current == '/' && next == '/') {
                result += "  ";
                ++i;
                state = State::LineComment;
            } else if (current == '/' && next == '*') {
                result += "  ";
                ++i;
                state = State::BlockComment;
            } else {
                if (current == '"' || current == '\'') {
                    quote = current;
                    state = State::String;
                }
                result.push_back(current);
            }
        } else if (state == State::LineComment) {
            if (current == '\n') {
                result.push_back(current);
                state = State::Code;
            } else {
                result.push_back(' ');
            }
        } else if (state == State::BlockComment) {
            if (current == '*' && next == '/') {
                result += "  ";
                ++i;
                state = State::Code;
            } else {
                result.push_back(current == '\n' ? '\n' : ' ');
            }
        } else {
            result.push_back(current);
            if (current == '\\' && next != 0) {
                result.push_back(next);
                ++i;
            } else if (current == quote) {
                state = State::Code;
            }
        }
    }
    return result;
}

std::vector<std::string> LogicalLines(std::string_view text) {
    std::vector<std::string> result;
    std::string pending;
    std::istringstream input{std::string(text)};
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bool continued = !line.empty() && line.back() == '\\';
        if (continued) line.pop_back();
        pending += line;
        pending.push_back(' ');
        if (!continued) {
            result.push_back(Trim(pending));
            pending.clear();
        }
    }
    if (!pending.empty()) result.push_back(Trim(pending));
    return result;
}

std::vector<std::string> SplitCommaList(std::string_view value) {
    std::vector<std::string> result;
    std::string current;
    char quote = 0;
    for (const char character : value) {
        if (character == '"' || character == '\'') {
            if (quote == character) quote = 0;
            else if (quote == 0) quote = character;
        }
        if (character == ',' && quote == 0) {
            const auto item = Trim(current);
            if (!item.empty()) result.push_back(item);
            current.clear();
        } else {
            current.push_back(character);
        }
    }
    const auto item = Trim(current);
    if (!item.empty()) result.push_back(item);
    return result;
}
void AddMacro(std::map<std::string, std::vector<std::string>>* macros,
              std::string name, std::string value) {
    name = ToLower(Trim(name));
    if (name.empty()) return;
    auto& values = (*macros)[name];
    if (std::find(values.begin(), values.end(), value) == values.end()) {
        values.push_back(std::move(value));
    }
}

void ParsePresetDefinitions(std::string_view text,
                            std::map<std::string, std::vector<std::string>>* macros) {
    for (const auto& line : LogicalLines(text)) {
        auto stripped = Trim(line);
        if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';') continue;
        const auto equals = stripped.find('=');
        if (equals == std::string::npos) continue;
        if (ToLower(Trim(std::string_view(stripped).substr(0, equals))) !=
            "preprocessordefinitions") {
            continue;
        }
        for (const auto& definition :
             SplitCommaList(std::string_view(stripped).substr(equals + 1))) {
            const auto separator = definition.find('=');
            const auto name = Trim(std::string_view(definition).substr(0, separator));
            const auto value = separator == std::string::npos
                                   ? std::string("1")
                                   : Trim(std::string_view(definition).substr(separator + 1));
            if (!name.empty()) AddMacro(macros, name, value);
        }
    }
}

void ParseShaderDefinitions(
    std::string_view text,
    std::map<std::string, std::vector<std::string>>* macros) {
    for (const auto& line : LogicalLines(StripComments(text))) {
        auto stripped = Trim(line);
        if (stripped.empty() || stripped[0] != '#') continue;
        auto rest = Trim(std::string_view(stripped).substr(1));
        if (!StartsWithInsensitive(rest, "define")) continue;
        if (rest.size() > 6 && !std::isspace(static_cast<unsigned char>(rest[6]))) continue;
        rest = Trim(std::string_view(rest).substr(6));
        const auto name_end = rest.find_first_of(" \t(");
        if (name_end == std::string::npos) continue;
        const auto name = rest.substr(0, name_end);
        const auto body = Trim(std::string_view(rest).substr(name_end));
        if (body.empty() || body.front() == '(') continue;
        AddMacro(macros, name, body);
    }
}

struct Expansion {
    std::string value;
    bool unresolved = false;
};

Expansion ExpandMacro(std::string_view expression,
                      const std::map<std::string, std::vector<std::string>>& macros,
                      int depth = 0) {
    if (depth > 16) return {Trim(expression), true};
    Expansion result;
    for (size_t i = 0; i < expression.size(); ++i) {
        const char current = expression[i];
        if (current == '"' || current == '\'') {
            const char quote = current;
            ++i;
            while (i < expression.size() && expression[i] != quote) {
                if (expression[i] == '\\' && i + 1 < expression.size()) {
                    result.value.push_back(expression[i + 1]);
                    ++i;
                } else {
                    result.value.push_back(expression[i]);
                    ++i;
                }
            }
            continue;
        }
        if (IsWordChar(current) && (current < '0' || current > '9')) {
            const auto start = i;
            while (i < expression.size() && IsWordChar(expression[i])) ++i;
            const std::string name(expression.substr(start, i - start));
            const auto found = macros.find(ToLower(name));
            if (found != macros.end() && !found->second.empty()) {
                const auto expanded = ExpandMacro(found->second.front(), macros, depth + 1);
                result.value += expanded.value;
                result.unresolved = result.unresolved || expanded.unresolved;
            } else {
                result.value += name;
                result.unresolved = true;
            }
            --i;
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(current))) {
            result.value.push_back(current);
        }
    }
    return result;
}
void AddQuotedFiles(std::string_view text, bool (*extension)(std::string_view),
                    std::vector<std::string>* values) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '"') continue;
        std::string value;
        ++i;
        while (i < text.size() && text[i] != '"') {
            if (text[i] == '\\' && i + 1 < text.size()) {
                value.push_back(text[i + 1]);
                ++i;
            } else {
                value.push_back(text[i]);
                ++i;
            }
        }
        if (extension(value)) values->push_back(std::move(value));
    }
}

std::optional<std::string> DelimitedExpression(std::string_view value) {
    auto trimmed = Trim(value);
    if (trimmed.empty()) return std::nullopt;
    const char opening = trimmed.front();
    const char closing = opening == '"' ? '"' : (opening == '<' ? '>' : 0);
    if (closing == 0) return trimmed;
    const auto end = trimmed.find(closing, 1);
    if (end == std::string::npos) return std::nullopt;
    return trimmed.substr(1, end - 1);
}

std::optional<std::string> DirectiveExpression(std::string_view line,
                                               std::string_view directive) {
    auto stripped = Trim(line);
    if (stripped.empty() || stripped.front() != '#') return std::nullopt;
    auto rest = Trim(std::string_view(stripped).substr(1));
    if (!StartsWithInsensitive(rest, directive)) return std::nullopt;
    if (rest.size() > directive.size() &&
        !std::isspace(static_cast<unsigned char>(rest[directive.size()]))) {
        return std::nullopt;
    }
    return DelimitedExpression(std::string_view(rest).substr(directive.size()));
}

}  // namespace

class FileIndex {
public:
    bool Build(const std::filesystem::path& root, std::string* error) {
        root_ = root;
        if (!DirectoryExists(root_)) {
            if (error) *error = "Shader source directory is missing: " +
                                 WideToUtf8(root_.wstring());
            return false;
        }
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(
                 root_, std::filesystem::directory_options::skip_permission_denied,
                 ec),
             end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const auto relative = Utf8Relative(it->path(), root_, ec);
            if (ec || relative.empty()) continue;
            files_.push_back({it->path(), relative, FileNameFromRelative(relative)});
        }
        if (ec) {
            if (error) *error = "Cannot inspect shader source: " + ec.message();
            return false;
        }
        std::sort(files_.begin(), files_.end(), [](const auto& left, const auto& right) {
            return ToLower(left.relative) < ToLower(right.relative);
        });
        for (size_t i = 0; i < files_.size(); ++i) {
            exact_[ToLower(files_[i].relative)] = i;
            by_name_[ToLower(files_[i].name)].push_back(i);
        }
        return true;
    }
    std::optional<IndexedFile> Resolve(std::string_view reference,
                                       const IndexedFile* context = nullptr) const {
        const auto normalized = NormalizeRelative(std::string(reference));
        if (normalized.empty()) return std::nullopt;
        if (context) {
            const auto parent = ParentRelative(context->relative);
            const auto relative = parent.empty() ? normalized : parent + "/" + normalized;
            const auto normalized_relative = NormalizeRelative(relative);
            const auto found = exact_.find(ToLower(normalized_relative));
            if (found != exact_.end()) return files_[found->second];
        }
        const auto exact = exact_.find(ToLower(normalized));
        if (exact != exact_.end()) return files_[exact->second];

        const auto name = ToLower(FileNameFromRelative(normalized));
        const auto named = by_name_.find(name);
        if (named == by_name_.end() || named->second.empty()) return std::nullopt;
        if (!context || named->second.size() == 1) return files_[named->second.front()];

        size_t best = named->second.front();
        int best_suffix = -1;
        for (const auto index : named->second) {
            const auto suffix = CommonParentSuffix(ParentRelative(context->relative),
                                                   ParentRelative(files_[index].relative));
            if (suffix > best_suffix) {
                best_suffix = suffix;
                best = index;
            }
        }
        return files_[best];
    }

    std::vector<IndexedFile> ResolvePrefix(std::string_view prefix) const {
        auto normalized = NormalizeRelative(std::string(prefix));
        while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
        if (normalized.empty()) return {};
        const auto lower = ToLower(normalized) + "/";
        std::vector<IndexedFile> result;
        for (const auto& file : files_) {
            if (ToLower(file.relative).starts_with(lower)) result.push_back(file);
        }
        return result;
    }

    const std::vector<IndexedFile>& files() const { return files_; }

private:
    static std::string Utf8Relative(const std::filesystem::path& path,
                                    const std::filesystem::path& root,
                                    std::error_code& ec) {
        const auto relative = std::filesystem::relative(path, root, ec);
        if (ec) return {};
        auto value = WideToUtf8(relative.wstring());
        std::replace(value.begin(), value.end(), '\\', '/');
        return value;
    }

    std::filesystem::path root_;
    std::vector<IndexedFile> files_;
    std::map<std::string, size_t> exact_;
    std::map<std::string, std::vector<size_t>> by_name_;
};
namespace {

bool AddShaderReference(const FileIndex& index, std::string_view reference,
                        const IndexedFile* context, std::set<std::string>* selected,
                        std::vector<IndexedFile>* pending, std::string* error) {
    const auto resolved = index.Resolve(reference, context);
    if (!resolved) {
        // A preset may retain a stale effect entry that is absent from the
        // full pack. Keep the switch usable and include every available
        // dependency instead of failing on that stale entry.
        return true;
    }
    const auto key = ToLower(resolved->relative);
    if (selected->insert(key).second) pending->push_back(*resolved);
    return true;
}

void AddQuotedShaderReferences(const FileIndex& index, std::string_view text,
                               const IndexedFile& current,
                               std::set<std::string>* selected,
                               std::vector<IndexedFile>* pending) {
    std::vector<std::string> references;
    AddQuotedFiles(text, [](std::string_view value) { return IsShaderExtension(value); },
                   &references);
    for (const auto& reference : references) {
        const auto resolved = index.Resolve(reference, &current);
        if (!resolved) continue;
        const auto key = ToLower(resolved->relative);
        if (selected->insert(key).second) pending->push_back(*resolved);
    }
}

bool CollectShaderDependencies(
    const FileIndex& shader_index,
    const std::map<std::string, std::vector<std::string>>& macros,
    const std::set<std::string>& effect_references,
    std::vector<IndexedFile>* selected_files,
    std::string* error) {
    std::set<std::string> selected;
    std::vector<IndexedFile> pending;
    for (const auto& reference : effect_references) {
        if (!AddShaderReference(shader_index, reference, nullptr, &selected, &pending,
                                error)) {
            return false;
        }
    }

    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto text = ReadUtf8(current.path);
        if (!text) {
            if (error) *error = "Cannot read shader: " + WideToUtf8(current.path.wstring());
            return false;
        }
        const auto stripped = StripComments(*text);
        for (const auto& line : LogicalLines(stripped)) {
            const auto include = DirectiveExpression(line, "include");
            if (include) {
                const bool direct_path =
                    include->find('/') != std::string::npos ||
                    include->find('\\') != std::string::npos ||
                    IsShaderExtension(*include);
                const auto expanded = direct_path ? Expansion{*include, false}
                                                  : ExpandMacro(*include, macros);
                if (expanded.unresolved) continue;
                const auto resolved = shader_index.Resolve(expanded.value, &current);
                if (!resolved) {
                    if (error) {
                        *error = "Shader include was not found: " + expanded.value +
                                 " (from " + current.relative + ")";
                    }
                    return false;
                }
                const auto key = ToLower(resolved->relative);
                if (selected.insert(key).second) pending.push_back(*resolved);
                continue;
            }
            const auto condition = DirectiveExpression(line, "if");
            if (condition) {
                const auto trimmed = Trim(*condition);
                if (!StartsWithInsensitive(trimmed, "exists")) continue;
                const auto expression = Trim(std::string_view(trimmed).substr(6));
                const bool direct_path =
                    expression.find('/') != std::string::npos ||
                    expression.find('\\') != std::string::npos ||
                    IsShaderExtension(expression);
                const auto expanded = direct_path ? Expansion{expression, false}
                                                  : ExpandMacro(expression, macros);
                if (expanded.unresolved) continue;
                const auto resolved = shader_index.Resolve(expanded.value, &current);
                if (!resolved) continue;
                const auto key = ToLower(resolved->relative);
                if (selected.insert(key).second) pending.push_back(*resolved);
            }
        }
        AddQuotedShaderReferences(shader_index, stripped, current, &selected, &pending);
    }

    selected_files->clear();
    for (const auto& file : shader_index.files()) {
        if (selected.contains(ToLower(file.relative))) selected_files->push_back(file);
    }
    return true;
}
void AddTextureFile(const FileIndex& texture_index, std::string_view reference,
                    const IndexedFile* context, std::set<std::string>* selected) {
    const auto resolved = texture_index.Resolve(reference, context);
    if (resolved) selected->insert(ToLower(resolved->relative));
}

void AddTexturePrefix(const FileIndex& texture_index, std::string_view prefix,
                      std::set<std::string>* selected) {
    for (const auto& file : texture_index.ResolvePrefix(prefix)) {
        selected->insert(ToLower(file.relative));
    }
}

std::vector<std::string> SourceExpressions(std::string_view text) {
    std::vector<std::string> result;
    const auto lower = ToLower(std::string(text));
    size_t position = 0;
    while ((position = lower.find("source", position)) != std::string::npos) {
        if ((position > 0 && IsWordChar(lower[position - 1])) ||
            (position + 6 < lower.size() && IsWordChar(lower[position + 6]))) {
            position += 6;
            continue;
        }
        auto cursor = position + 6;
        while (cursor < lower.size() && std::isspace(static_cast<unsigned char>(lower[cursor]))) ++cursor;
        if (cursor >= lower.size() || lower[cursor] != '=') {
            position += 6;
            continue;
        }
        ++cursor;
        const auto end = lower.find(';', cursor);
        if (end == std::string::npos) break;
        result.push_back(Trim(std::string_view(text).substr(cursor, end - cursor)));
        position = end + 1;
    }
    return result;
}

void CollectTextureDependencies(
    const FileIndex& texture_index,
    const std::vector<IndexedFile>& shader_files,
    const std::map<std::string, std::vector<std::string>>& macros,
    std::vector<IndexedFile>* selected_textures,
    bool* use_all_textures) {
    std::set<std::string> selected;
    for (const auto& shader : shader_files) {
        const auto text = ReadUtf8(shader.path).value_or(std::string{});
        const auto stripped = StripComments(text);
        std::vector<std::string> quoted;
        AddQuotedFiles(stripped,
                       [](std::string_view value) { return IsTextureExtension(value); },
                       &quoted);
        for (const auto& reference : quoted) AddTextureFile(texture_index, reference, &shader, &selected);

        for (const auto& expression : SourceExpressions(stripped)) {
            const auto expanded = ExpandMacro(expression, macros);
            auto value = Trim(expanded.value);
            if (value.find('?') != std::string::npos ||
                value.find('(') != std::string::npos ||
                value.find(')') != std::string::npos) {
                continue;
            }
            if (IsTextureExtension(value)) {
                AddTextureFile(texture_index, value, &shader, &selected);
            }
            const auto slash = value.find_last_of('/');
            if (slash != std::string::npos) {
                const auto prefix = std::string_view(value).substr(0, slash + 1);
                AddTexturePrefix(texture_index, prefix, &selected);
            }
            if (expanded.unresolved &&
                (value.find("FILE") != std::string::npos ||
                 value.find("TEXTURE") != std::string::npos ||
                 value.find("LUT") != std::string::npos ||
                 value.find("IMAGE") != std::string::npos ||
                 value.find("PATH") != std::string::npos ||
                 value.find("SOURCE") != std::string::npos)) {
                *use_all_textures = true;
            }
        }
    }
    selected_textures->clear();
    if (*use_all_textures) {
        for (const auto& file : texture_index.files()) selected_textures->push_back(file);
    } else {
        for (const auto& file : texture_index.files()) {
            if (selected.contains(ToLower(file.relative))) selected_textures->push_back(file);
        }
    }
}

}  // namespace
bool ResolvePresetShaderDependencies(
    const std::filesystem::path& presets_root,
    const std::filesystem::path& reshade_shaders_root,
    ShaderDependencyFiles* result,
    std::string* error) {
    if (error) error->clear();
    if (!result) {
        if (error) *error = "Shader dependency output is null";
        return false;
    }
    result->shader_files.clear();
    result->texture_files.clear();
    result->preset_count = 0;
    if (!DirectoryExists(presets_root)) {
        if (error) *error = "ReShade Presets directory is missing";
        return false;
    }

    FileIndex shader_index;
    FileIndex texture_index;
    if (!shader_index.Build(reshade_shaders_root / L"Shaders", error) ||
        !texture_index.Build(reshade_shaders_root / L"Textures", error)) {
        return false;
    }

    std::map<std::string, std::vector<std::string>> macros;
    for (const auto& file : shader_index.files()) {
        if (const auto text = ReadUtf8(file.path)) ParseShaderDefinitions(*text, &macros);
    }

    const auto config_root = reshade_shaders_root.parent_path();
    std::error_code ec;
    if (DirectoryExists(config_root)) {
        for (std::filesystem::directory_iterator it(
                 config_root, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec) || it->path().extension() != L".ini") continue;
            if (const auto text = ReadUtf8(it->path())) ParsePresetDefinitions(*text, &macros);
        }
    }

    std::set<std::string> effect_references;
    ec.clear();
    for (std::filesystem::recursive_directory_iterator it(
             presets_root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != L".ini") continue;
        const auto text = ReadUtf8(it->path());
        if (!text) continue;
        ++result->preset_count;
        ParsePresetDefinitions(*text, &macros);
        for (const auto& line : LogicalLines(StripComments(*text))) {
            const auto equals = line.find('=');
            if (equals == std::string::npos ||
                ToLower(Trim(std::string_view(line).substr(0, equals))) != "techniques") {
                continue;
            }
            for (const auto& item : SplitCommaList(std::string_view(line).substr(equals + 1))) {
                const auto at = item.find_last_of('@');
                const auto reference = Trim(std::string_view(item).substr(
                    at == std::string::npos ? 0 : at + 1));
                if (IsShaderExtension(reference)) effect_references.insert(reference);
            }
        }
    }
    if (ec) {
        if (error) *error = "Cannot inspect ReShade Presets directory: " + ec.message();
        return false;
    }
    if (effect_references.empty()) {
        if (error) *error = "No active ReShade Techniques were found in Presets";
        return false;
    }

    std::vector<IndexedFile> shader_files;
    if (!CollectShaderDependencies(shader_index, macros, effect_references, &shader_files,
                                   error)) {
        return false;
    }
    std::vector<IndexedFile> texture_files;
    bool use_all_textures = false;
    CollectTextureDependencies(texture_index, shader_files, macros, &texture_files,
                               &use_all_textures);
    for (const auto& file : shader_files) result->shader_files.push_back(file.path);
    for (const auto& file : texture_files) result->texture_files.push_back(file.path);
    return true;
}
bool BuildShaderPackManifestFromDirectory(
    const std::filesystem::path& root,
    std::string_view kind,
    Json* manifest,
    std::string* error) {
    if (error) error->clear();
    if (!manifest || !DirectoryExists(root)) {
        if (error) *error = "Shader manifest directory is missing";
        return false;
    }
    std::error_code ec;
    std::vector<std::pair<std::string, std::filesystem::path>> files;
    for (std::filesystem::recursive_directory_iterator it(
             root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        auto relative = std::filesystem::relative(it->path(), root, ec);
        if (ec) break;
        auto text = WideToUtf8(relative.wstring());
        std::replace(text.begin(), text.end(), '\\', '/');
        files.emplace_back(std::move(text), it->path());
    }
    if (ec) {
        if (error) *error = "Cannot inspect shader output: " + ec.message();
        return false;
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        return ToLower(left.first) < ToLower(right.first);
    });
    Json entries = Json::array();
    for (const auto& [relative, path] : files) {
        std::error_code size_ec;
        const auto size = std::filesystem::file_size(path, size_ec);
        if (size_ec) {
            if (error) *error = "Cannot read shader size: " + relative;
            return false;
        }
        entries.push_back({{"path", relative},
                           {"size", size},
                           {"sha256", Sha256File(path)}});
    }
    if (entries.empty()) {
        if (error) *error = "Generated lite shader set is empty";
        return false;
    }
    *manifest = {{"schema_version", 1},
                {"pack_id", std::string(kind) + "-dynamic"},
                {"kind", std::string(kind)},
                {"files", std::move(entries)}};
    return true;
}

}  // namespace rs