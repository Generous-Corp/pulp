// SPDX-License-Identifier: MIT
//
// Implementation of the versioned import detector.

#include "import_detect.hpp"

#include "../cli/json_parser.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <regex>
#include <set>
#include <sstream>
#include <string_view>

namespace fs = std::filesystem;

namespace pulp::import_detect {

namespace {

using pulp::cli::pkg::JsonParser;
using pulp::cli::pkg::JsonValue;

std::string read_text_file(const fs::path& p) {
    std::ifstream f(p);
    if (!f.is_open()) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strict JSON syntax check over a whole document. The shared tolerant parser
// reads as much of a malformed text as it can and stops quietly, so a manifest
// or probe such as `{"a": 1} trailing` or one with an unterminated string would
// be read as its valid prefix. This validator accepts only one complete JSON
// value surrounded by optional whitespace, which callers check before handing
// the text to the tolerant parser.
class StrictJsonValidator {
  public:
    explicit StrictJsonValidator(std::string_view text) : text_(text) {}

    bool valid() {
        skip_ws();
        if (!value(0))
            return false;
        skip_ws();
        return pos_ == text_.size();
    }

  private:
    static constexpr int kMaxDepth = 256;

    bool at_end() const {
        return pos_ >= text_.size();
    }
    char cur() const {
        return text_[pos_];
    }

    void skip_ws() {
        while (!at_end() && (cur() == ' ' || cur() == '\t' || cur() == '\n' || cur() == '\r'))
            ++pos_;
    }

    bool literal(std::string_view word) {
        if (text_.substr(pos_, word.size()) != word)
            return false;
        pos_ += word.size();
        return true;
    }

    bool digits() {
        const size_t start = pos_;
        while (!at_end() && cur() >= '0' && cur() <= '9')
            ++pos_;
        return pos_ > start;
    }

    bool number() {
        if (!at_end() && cur() == '-')
            ++pos_;
        if (at_end())
            return false;
        if (cur() == '0') {
            ++pos_;
        } else if (!digits()) {
            return false;
        }
        if (!at_end() && cur() == '.') {
            ++pos_;
            if (!digits())
                return false;
        }
        if (!at_end() && (cur() == 'e' || cur() == 'E')) {
            ++pos_;
            if (!at_end() && (cur() == '+' || cur() == '-'))
                ++pos_;
            if (!digits())
                return false;
        }
        return true;
    }

    bool string() {
        if (at_end() || cur() != '"')
            return false;
        ++pos_;
        while (!at_end()) {
            const auto c = static_cast<unsigned char>(cur());
            ++pos_;
            if (c == '"')
                return true;
            if (c < 0x20)
                return false;
            if (c != '\\')
                continue;
            if (at_end())
                return false;
            const char esc = cur();
            ++pos_;
            if (esc == 'u') {
                for (int i = 0; i < 4; ++i) {
                    if (at_end() || !std::isxdigit(static_cast<unsigned char>(cur())))
                        return false;
                    ++pos_;
                }
            } else if (std::string_view("\"\\/bfnrt").find(esc) == std::string_view::npos) {
                return false;
            }
        }
        return false; // ran off the end inside the string
    }

    bool array(int depth) {
        ++pos_; // '['
        skip_ws();
        if (!at_end() && cur() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            if (!value(depth + 1))
                return false;
            skip_ws();
            if (at_end())
                return false;
            if (cur() == ',') {
                ++pos_;
                continue;
            }
            if (cur() == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool object(int depth) {
        ++pos_; // '{'
        skip_ws();
        if (!at_end() && cur() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            if (!string())
                return false;
            skip_ws();
            if (at_end() || cur() != ':')
                return false;
            ++pos_;
            skip_ws();
            if (!value(depth + 1))
                return false;
            skip_ws();
            if (at_end())
                return false;
            if (cur() == ',') {
                ++pos_;
                continue;
            }
            if (cur() == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool value(int depth) {
        if (depth > kMaxDepth || at_end())
            return false;
        switch (cur()) {
        case '{':
            return object(depth);
        case '[':
            return array(depth);
        case '"':
            return string();
        case 't':
            return literal("true");
        case 'f':
            return literal("false");
        case 'n':
            return literal("null");
        default:
            return number();
        }
    }

    std::string_view text_;
    size_t pos_ = 0;
};

bool is_whole_json_document(const std::string& text) {
    return StrictJsonValidator(text).valid();
}

std::string json_escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char ch : input) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    std::ostringstream ss;
                    ss << "\\u" << std::hex << std::setw(4)
                       << std::setfill('0')
                       << static_cast<int>(static_cast<unsigned char>(ch));
                    out += ss.str();
                } else {
                    out += ch;
                }
                break;
        }
    }
    return out;
}

FingerprintClause parse_clause(const JsonValue& v) {
    FingerprintClause c;
    if (v.type != JsonValue::Object) return c;
    if (auto* k = v.get("kind"); k && k->type == JsonValue::String) {
        c.raw_kind = k->str_val;
        if (k->str_val == "directory-files")
            c.kind = FingerprintClause::Kind::directory_files;
        else if (k->str_val == "html-script-src")
            c.kind = FingerprintClause::Kind::html_script_src;
        else if (k->str_val == "html-script-type")
            c.kind = FingerprintClause::Kind::html_script_type;
        else if (k->str_val == "tailwind-config-token")
            c.kind = FingerprintClause::Kind::tailwind_config_token;
        else if (k->str_val == "filename")
            c.kind = FingerprintClause::Kind::filename;
        else if (k->str_val == "frontmatter-fence")
            c.kind = FingerprintClause::Kind::frontmatter_fence;
        else if (k->str_val == "frontmatter-key")
            c.kind = FingerprintClause::Kind::frontmatter_key;
        else if (k->str_val == "json-key-equals")
            c.kind = FingerprintClause::Kind::json_key_equals;
    }
    if (auto* files = v.get("files"); files && files->type == JsonValue::Array)
        c.files = files->as_string_array();
    if (auto* re = v.get("regex"); re && re->type == JsonValue::String)
        c.regex = re->str_val;
    if (auto* val = v.get("value"); val && val->type == JsonValue::String)
        c.value = val->str_val;
    if (auto* any = v.get("any-of"); any && any->type == JsonValue::Array)
        c.any_of = any->as_string_array();
    if (auto* req = v.get("required"); req && req->type == JsonValue::String)
        c.required = req->str_val;
    if (auto* pp = v.get("path"); pp && pp->type == JsonValue::String)
        c.path = pp->str_val;
    return c;
}

// Lowercase + trim helper for tag-attr scrapes.
std::string lower_trim(std::string s) {
    auto first = s.find_first_not_of(" \t\r\n");
    auto last = s.find_last_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    s = s.substr(first, last - first + 1);
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_html_space(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

// The attributes of one opening tag, read with HTML's quoting rules so text
// inside one attribute's quoted value never counts as another attribute.
struct OpenTag {
    std::vector<std::pair<std::string, std::string>> attrs; // lowercase name, raw value
    size_t end = std::string::npos; // index past the closing '>'; npos if it never closes
    bool self_closing = false;      // the tag ends in "/>"
};

// Parse the attributes that follow a tag name ending at `name_end`.
OpenTag parse_open_tag(const std::string& html, size_t name_end) {
    OpenTag tag;
    size_t i = name_end;
    while (i < html.size()) {
        bool slash = false;
        while (i < html.size() && (is_html_space(html[i]) || html[i] == '/')) {
            slash = html[i] == '/';
            ++i;
        }
        if (i >= html.size())
            break;
        if (html[i] == '>') {
            tag.end = i + 1;
            tag.self_closing = slash;
            return tag;
        }
        const size_t name_start = i;
        while (i < html.size() && !is_html_space(html[i]) && html[i] != '=' && html[i] != '>' &&
               html[i] != '/')
            ++i;
        if (i == name_start) { // a stray '=' with no attribute name
            ++i;
            continue;
        }
        std::string name = lower_trim(html.substr(name_start, i - name_start));
        const size_t after_name = i;
        while (i < html.size() && is_html_space(html[i]))
            ++i;
        if (i >= html.size() || html[i] != '=') {
            i = after_name; // a bare attribute carries no value
            continue;
        }
        // Whitespace is allowed on both sides of the equals sign.
        ++i;
        while (i < html.size() && is_html_space(html[i]))
            ++i;
        if (i >= html.size())
            break;
        std::string value;
        if (html[i] == '"' || html[i] == '\'') {
            const char quote = html[i++];
            const auto close = html.find(quote, i);
            if (close == std::string::npos)
                return tag; // unterminated value
            value = html.substr(i, close - i);
            i = close + 1;
        } else {
            const size_t start = i;
            while (i < html.size() && !is_html_space(html[i]) && html[i] != '>')
                ++i;
            value = html.substr(start, i - start);
        }
        tag.attrs.emplace_back(std::move(name), std::move(value));
    }
    return tag;
}

// Visit each <script> element with its opening tag and body text. Every tag is
// read with its quoting rules, and comments and raw-text elements are skipped,
// so script-shaped text inside another tag's attribute, a comment, a
// <style>/<textarea>/<title>/<xmp> body or a script body is never mistaken for
// a script. Hand-rolled to keep a full HTML parser out of the CLI build.
template <typename Visit> void for_each_script(const std::string& html, Visit&& visit) {
    std::string lower = html;
    for (auto& c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t i = 0;
    while (true) {
        const auto lt = lower.find('<', i);
        if (lt == std::string::npos || lt + 1 >= lower.size())
            break;
        if (lower.compare(lt, 4, "<!--") == 0) {
            const auto comment_end = lower.find("-->", lt + 4);
            if (comment_end == std::string::npos)
                break;
            i = comment_end + 3;
            continue;
        }
        if (!std::isalpha(static_cast<unsigned char>(lower[lt + 1]))) {
            i = lt + 1; // a closing tag, doctype or stray '<'
            continue;
        }
        size_t name_end = lt + 1;
        while (
            name_end < lower.size() &&
            (std::isalnum(static_cast<unsigned char>(lower[name_end])) || lower[name_end] == '-'))
            ++name_end;
        const std::string name = lower.substr(lt + 1, name_end - lt - 1);
        const auto tag = parse_open_tag(html, name_end);
        if (tag.end == std::string::npos)
            break;

        const bool is_script = name == "script";
        const bool raw_text =
            is_script || name == "style" || name == "textarea" || name == "title" || name == "xmp";
        // `<script/>` is an empty element; searching for its closing tag would
        // swallow the next script.
        if (!raw_text || (is_script && tag.self_closing)) {
            if (is_script)
                visit(tag, std::string_view{});
            i = tag.end;
            continue;
        }
        // A raw-text body is not markup: resume after its closing tag.
        auto body_end = lower.find("</" + name, tag.end);
        if (body_end == std::string::npos)
            body_end = html.size();
        if (is_script)
            visit(tag, std::string_view(html).substr(tag.end, body_end - tag.end));
        i = body_end;
    }
}

// The value of `attr` on every <script> element in `html`.
std::vector<std::string> scrape_script_attr(const std::string& html, const std::string& attr) {
    std::vector<std::string> out;
    const std::string wanted = lower_trim(attr);
    for_each_script(html, [&](const OpenTag& tag, std::string_view) {
        for (const auto& [name, value] : tag.attrs) {
            if (name == wanted) { // HTML keeps the first of duplicate attributes
                out.push_back(value);
                break;
            }
        }
    });
    return out;
}

// Remove `//` and `/* */` comments from script text, leaving string and
// template literals intact so a value such as "https://..." does not hide the
// keys that follow it on the same line.
std::string strip_js_comments(const std::string& code) {
    std::string out;
    out.reserve(code.size());
    for (size_t i = 0; i < code.size();) {
        const char c = code[i];
        if (c == '"' || c == '\'' || c == '`') {
            size_t j = i + 1;
            while (j < code.size() && code[j] != c) {
                if (code[j] == '\\' && j + 1 < code.size())
                    ++j;
                ++j;
            }
            j = std::min(j + 1, code.size());
            out.append(code, i, j - i);
            i = j;
        } else if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
            i = code.find('\n', i);
            if (i == std::string::npos)
                break;
        } else if (c == '/' && i + 1 < code.size() && code[i + 1] == '*') {
            const auto close = code.find("*/", i + 2);
            if (close == std::string::npos)
                break;
            out.push_back(' ');
            i = close + 2;
        } else {
            out.push_back(c);
            ++i;
        }
    }
    return out;
}

// Scrape property names from the inline scripts that assign a Tailwind config
// (`tailwind.config = {...}` or `window.tailwind = {...}`). Only those script
// bodies count, with JS comments removed: plain JSON, unrelated scripts and
// commented-out configs carry the same key shape but are not a Tailwind
// fingerprint. The detector matches against any-of clauses, so this surfaces
// representative keys; it does not rebuild a tree.
std::vector<std::string> scrape_tailwind_tokens(const std::string& html) {
    std::set<std::string> seen;
    // Quoted identifier-like keys ("<ident>": or '<ident>':), loose enough to
    // handle Material 3 hyphenated tokens like "surface-container".
    static const std::regex token_re(R"REX((["'])([a-zA-Z][a-zA-Z0-9_-]{1,40})\1\s*:)REX",
                                     std::regex::ECMAScript);
    static const std::regex config_re(R"REX((^|[^A-Za-z0-9_$])tailwind(\.config)?\s*=[^=])REX",
                                      std::regex::ECMAScript);
    for_each_script(html, [&](const OpenTag&, std::string_view raw) {
        const auto body = strip_js_comments(std::string(raw));
        if (!std::regex_search(body, config_re))
            return;
        auto begin = std::sregex_iterator(body.begin(), body.end(), token_re);
        for (auto it = begin; it != std::sregex_iterator{}; ++it)
            seen.insert((*it)[2].str());
    });
    return {seen.begin(), seen.end()};
}

}  // namespace

// ── Manifest parsing ───────────────────────────────────────────────────

std::optional<ImportsManifest> parse_compat_json(const std::string& text) {
    if (text.empty() || !is_whole_json_document(text))
        return std::nullopt;
    JsonParser p{text, 0};
    JsonValue root;
    try { root = p.parse(); }
    catch (...) { return std::nullopt; }
    if (root.type != JsonValue::Object) return std::nullopt;

    ImportsManifest m;
    if (auto* sv = root.get("compat-schema-version");
        sv && sv->type == JsonValue::String)
        m.compat_schema_version = sv->str_val;

    auto* imports = root.get("imports");
    if (!imports || imports->type != JsonValue::Object) return std::nullopt;

    for (const auto& [src_name, src_val] : imports->obj()) {
        if (src_val.type != JsonValue::Object) continue;
        SourceEntry s;
        s.source = src_name;
        if (auto* pv = src_val.get("parser-version");
            pv && pv->type == JsonValue::String)
            s.parser_version = pv->str_val;

        if (auto* dfs = src_val.get("detected-formats");
            dfs && dfs->type == JsonValue::Array) {
            for (const auto& f : dfs->arr()) {
                if (f.type != JsonValue::Object) continue;
                FormatEntry e;
                e.parser_version = s.parser_version;
                if (auto* fv = f.get("format-version");
                    fv && fv->type == JsonValue::String)
                    e.format_version = fv->str_val;
                if (auto* iv = f.get("introduced");
                    iv && iv->type == JsonValue::String)
                    e.introduced = iv->str_val;
                if (auto* dv = f.get("deprecated");
                    dv && dv->type == JsonValue::String)
                    e.deprecated = dv->str_val;
                if (auto* nv = f.get("notes");
                    nv && nv->type == JsonValue::String)
                    e.notes = nv->str_val;
                if (auto* mv = f.get("match");
                    mv && mv->type == JsonValue::String)
                    e.match = mv->str_val;
                if (auto* cv = f.get("min-confidence-pct");
                    cv && cv->type == JsonValue::Number)
                    e.min_confidence_pct = static_cast<int>(cv->num_val);
                if (auto* fp = f.get("fingerprint");
                    fp && fp->type == JsonValue::Array) {
                    for (const auto& cl : fp->arr())
                        e.fingerprint.push_back(parse_clause(cl));
                }
                s.formats.push_back(std::move(e));
            }
        }
        m.sources.push_back(std::move(s));
    }
    return m;
}

fs::path find_compat_json(const fs::path& start_dir) {
    fs::path cur = fs::absolute(start_dir);
    for (int i = 0; i < 32; ++i) {
        auto candidate = cur / "compat.json";
        std::error_code ec;
        if (fs::exists(candidate, ec) && !ec)
            return candidate;
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

// ── Fingerprinting ─────────────────────────────────────────────────────

InputSnapshot snapshot_input(const fs::path& input) {
    InputSnapshot snap;
    snap.root = input;
    // Every filesystem query uses the error_code overloads, so an
    // inaccessible path yields an empty snapshot instead of throwing.
    std::error_code input_ec;
    if (!fs::exists(input, input_ec) || input_ec)
        return snap;

    const bool input_is_directory = fs::is_directory(input, input_ec);
    if (input_ec)
        return snap;
    if (input_is_directory) {
        snap.is_directory = true;
        std::error_code ec;
        std::vector<fs::path> html_candidates;
        std::vector<fs::path> markdown_candidates;
        for (auto& entry : fs::directory_iterator(input, ec)) {
            if (ec) break;
            auto path = entry.path();
            // directory-files names files, so a subdirectory that happens to
            // be called code.html does not count as one.
            std::error_code file_ec;
            if (entry.is_regular_file(file_ec)) {
                snap.directory_basenames.push_back(path.filename().string());
                auto ext = lower_trim(path.extension().string());
                if (ext == ".html" || ext == ".htm")
                    html_candidates.push_back(path);
                else if (lower_trim(path.filename().string()) == "design.md")
                    markdown_candidates.push_back(path);
            }
        }
        std::sort(snap.directory_basenames.begin(), snap.directory_basenames.end());
        std::sort(html_candidates.begin(), html_candidates.end());

        // Prefer code.html (Stitch-style), then index.html.
        for (auto candidate : {"code.html", "index.html"}) {
            auto p = input / candidate;
            std::error_code candidate_ec;
            if (fs::is_regular_file(p, candidate_ec)) {
                snap.html_text = read_text_file(p);
                break;
            }
        }
        if (snap.html_text.empty() && !html_candidates.empty())
            snap.html_text = read_text_file(html_candidates.front());
        // A DESIGN.md-only export has no HTML primary. Promote its Markdown
        // member to the primary text so filename and frontmatter fingerprints
        // detect the directory just like a direct DESIGN.md input.
        if (snap.html_text.empty() && !markdown_candidates.empty()) {
            std::sort(markdown_candidates.begin(), markdown_candidates.end());
            snap.filename = markdown_candidates.front().filename().string();
            snap.html_text = read_text_file(markdown_candidates.front());
        }
    } else {
        snap.filename = input.filename().string();
        snap.directory_basenames.push_back(snap.filename);
        snap.html_text = read_text_file(input);
    }

    if (!snap.html_text.empty()) {
        snap.script_srcs = scrape_script_attr(snap.html_text, "src");
        snap.script_types = scrape_script_attr(snap.html_text, "type");
        snap.tailwind_tokens = scrape_tailwind_tokens(snap.html_text);
    }

    // ── DESIGN.md frontmatter probe ────────────────────────────────────
    // Cheap leading-bytes check: only walk the file as frontmatter when it
    // starts with `---` followed by a newline. Then look for the closing
    // fence and collect top-level YAML keys. Hand-rolled rather than
    // pulling yaml-cpp into the detector library — keeps the detector
    // unit tests fast and the detect-only path zero-cost on non-MD inputs.
    auto probe_frontmatter = [&snap](const std::string& text) {
        if (text.size() < 4 || text.substr(0, 3) != "---") return;
        if (text[3] != '\n' && text[3] != '\r') return;
        size_t i = (text[3] == '\r' && text.size() > 4 && text[4] == '\n') ? 5 : 4;
        // Find a line that is exactly "---" (optionally with trailing CR).
        size_t close = std::string::npos;
        for (size_t pos = i; pos < text.size(); ) {
            size_t eol = text.find('\n', pos);
            std::string line = text.substr(pos, (eol == std::string::npos ? text.size() : eol) - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            // Trim trailing spaces.
            while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
            if (line == "---") { close = pos; break; }
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
        if (close == std::string::npos) return;
        snap.has_frontmatter_fence = true;
        // Walk every top-level YAML key — defined as `^[A-Za-z_][A-Za-z0-9_-]*:`
        // with zero leading whitespace, between the opening and closing fences.
        for (size_t pos = i; pos < close; ) {
            size_t eol = text.find('\n', pos);
            size_t end = (eol == std::string::npos || eol > close) ? close : eol;
            std::string line = text.substr(pos, end - pos);
            if (eol == std::string::npos) pos = close;
            else pos = eol + 1;
            if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '#') continue;
            // Strip CR.
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key = line.substr(0, colon);
            // Validate key shape.
            bool ok = !key.empty() && (std::isalpha(static_cast<unsigned char>(key[0])) || key[0] == '_');
            for (char c : key) {
                if (!ok) break;
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) ok = false;
            }
            if (ok) snap.frontmatter_keys.push_back(key);
        }
    };
    if (!snap.html_text.empty()) {
        // The `html_text` field is also the "primary text" for any input.
        // Probe only when the filename ends in `.md` to avoid wasting
        // cycles on non-Markdown inputs.
        std::string lower_name = snap.filename;
        std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower_name.size() >= 3 && lower_name.substr(lower_name.size() - 3) == ".md")
            probe_frontmatter(snap.html_text);
    }
    return snap;
}

bool match_clause(const FingerprintClause& clause, const InputSnapshot& snap) {
    switch (clause.kind) {
        case FingerprintClause::Kind::directory_files: {
            // Only a directory export has member files; a single file whose
            // name happens to match never satisfies this clause.
            if (!snap.is_directory || clause.files.empty())
                return false;
            for (const auto& want : clause.files) {
                bool found = false;
                for (const auto& have : snap.directory_basenames) {
                    if (have == want) { found = true; break; }
                }
                if (!found) return false;
            }
            return true;
        }
        case FingerprintClause::Kind::html_script_src: {
            if (clause.regex.empty() || snap.script_srcs.empty()) return false;
            std::regex re;
            try { re = std::regex(clause.regex, std::regex::ECMAScript); }
            catch (...) { return false; }
            for (const auto& src : snap.script_srcs)
                if (std::regex_search(src, re)) return true;
            return false;
        }
        case FingerprintClause::Kind::html_script_type: {
            if (clause.value.empty() || snap.script_types.empty()) return false;
            auto want = lower_trim(clause.value);
            for (const auto& t : snap.script_types)
                if (lower_trim(t) == want) return true;
            return false;
        }
        case FingerprintClause::Kind::tailwind_config_token: {
            if (clause.any_of.empty() || snap.tailwind_tokens.empty()) return false;
            for (const auto& want : clause.any_of) {
                for (const auto& have : snap.tailwind_tokens)
                    if (have == want) return true;
            }
            return false;
        }
        case FingerprintClause::Kind::filename: {
            if (clause.regex.empty() || snap.filename.empty()) return false;
            // Honor leading `(?i)` as a case-insensitive flag rather than
            // an inline group — libc++'s ECMAScript engine handles
            // `(?i)` unevenly across versions, and this is the only
            // flag DESIGN.md's fingerprint needs.
            std::string pattern = clause.regex;
            auto flags = std::regex::ECMAScript;
            if (pattern.compare(0, 4, "(?i)") == 0) {
                pattern = pattern.substr(4);
                flags = flags | std::regex::icase;
            }
            std::regex re;
            try { re = std::regex(pattern, flags); }
            catch (...) { return false; }
            return std::regex_search(snap.filename, re);
        }
        case FingerprintClause::Kind::frontmatter_fence: {
            // The snapshot only recognizes a `---` fence, so a clause asking
            // for any other fence value cannot match. Empty means presence.
            if (!clause.value.empty() && clause.value != "---")
                return false;
            return snap.has_frontmatter_fence;
        }
        case FingerprintClause::Kind::frontmatter_key: {
            if (snap.frontmatter_keys.empty()) return false;
            if (!clause.required.empty()) {
                for (const auto& have : snap.frontmatter_keys)
                    if (have == clause.required) return true;
                return false;
            }
            for (const auto& want : clause.any_of) {
                for (const auto& have : snap.frontmatter_keys)
                    if (have == want) return true;
            }
            return false;
        }
        case FingerprintClause::Kind::json_key_equals: {
            // Parse snap.html_text as JSON (the field name is historical —
            // snapshot_input reads any text file into it). Walk the dotted
            // path and compare the resulting string value to clause.value.
            // Returns false on any parse failure / missing key / type
            // mismatch.
            if (clause.path.empty() || clause.value.empty() || snap.html_text.empty())
                return false;
            // A text that is not one whole JSON document never matches, even
            // when its leading bytes parse.
            if (!is_whole_json_document(snap.html_text))
                return false;
            try {
                // Brace aggregate-init (NOT parens): JsonParser is an aggregate
                // with a `const std::string& src` member and no constructor, so
                // `JsonParser p(snap.html_text)` is *parenthesized* aggregate init,
                // which needs C++20 P0960. The self-hosted macOS PR lane's clang
                // supports it, but the GitHub-hosted release runner's older Apple
                // clang does NOT (even at -std=c++20) — there it fails with "no
                // matching constructor", which silently broke every GitHub Release
                // since #3138 (sign-and-release.yml's Build step). Braces are plain
                // aggregate init — valid on every toolchain.
                JsonParser p{snap.html_text};
                auto root = p.parse();
                const JsonValue* cur = &root;
                std::string remaining = clause.path;
                while (!remaining.empty()) {
                    auto dot = remaining.find('.');
                    std::string segment = (dot == std::string::npos)
                                              ? remaining
                                              : remaining.substr(0, dot);
                    if (cur->type != JsonValue::Object) return false;
                    cur = cur->get(segment);
                    if (cur == nullptr) return false;
                    if (dot == std::string::npos) break;
                    remaining = remaining.substr(dot + 1);
                }
                if (cur == nullptr || cur->type != JsonValue::String) return false;
                return cur->str_val == clause.value;
            } catch (...) {
                return false;
            }
        }
        case FingerprintClause::Kind::unknown:
        default:
            return false;
    }
}

DetectionResult detect(const ImportsManifest& manifest, const InputSnapshot& snap) {
    DetectionResult best;
    best.ok = true;

    int best_matched = -1;
    for (const auto& src : manifest.sources) {
        for (const auto& fmt : src.formats) {
            int matched = 0;
            std::vector<std::string> matched_kinds;
            std::vector<std::string> unmatched_kinds;
            for (const auto& cl : fmt.fingerprint) {
                if (match_clause(cl, snap)) {
                    ++matched;
                    matched_kinds.push_back(cl.raw_kind);
                } else {
                    unmatched_kinds.push_back(cl.raw_kind);
                }
            }
            const int total = static_cast<int>(fmt.fingerprint.size());
            const int confidence = total > 0 ? (matched * 100 / total) : 0;
            // Strict modes (DESIGN.md): reject this format unless every clause
            // matches (match="all-of") or the confidence clears the floor
            // (min_confidence_pct). This prevents generic Markdown files
            // with `---fence---` from masquerading as DESIGN.md.
            if (fmt.match == "all-of" && matched < total) continue;
            if (fmt.min_confidence_pct > 0 && confidence < fmt.min_confidence_pct) continue;
            // Prefer the highest confidence ratio first: a format with a
            // small fingerprint can be a much stronger match than one with
            // more raw matches inside a larger fingerprint. Raw match count
            // only breaks exact ties, and manifest order settles the rest.
            const auto lhs = static_cast<long long>(matched) * best.total_clauses;
            const auto rhs = static_cast<long long>(best.matched_clauses) * total;
            const bool better =
                best_matched < 0 || lhs > rhs || (lhs == rhs && matched > best_matched);
            if (matched > 0 && better) {
                best.source = src.source;
                best.format_version = fmt.format_version;
                best.parser_version = fmt.parser_version;
                best.matched_clauses = matched;
                best.total_clauses = total;
                best.confidence_pct = total > 0 ? (matched * 100 / total) : 0;
                best.matched_kinds = std::move(matched_kinds);
                best.unmatched_kinds = std::move(unmatched_kinds);
                best_matched = matched;
            }
        }
    }
    return best;
}

// ── Reporting ──────────────────────────────────────────────────────────

NewFormatReport build_new_format_report(const ImportsManifest& manifest,
                                        const InputSnapshot& snap,
                                        const DetectionResult& closest) {
    NewFormatReport r;
    r.candidate_source = closest.source;
    r.based_on_source = closest.source;
    r.based_on_format_version = closest.format_version;
    if (!closest.format_version.empty())
        r.candidate_format_version = closest.format_version + "+next";
    else
        r.candidate_format_version.clear();

    // With no closest match there is no baseline to diff against, and the
    // report stays empty rather than drafting an entry from guessed data.
    if (closest.source.empty())
        return r;

    // Diff tailwind tokens against the closest format's any-of list. A
    // format that fingerprints no tokens at all still reports every input
    // token as an addition.
    std::set<std::string> known;
    for (const auto& src : manifest.sources) {
        if (src.source != closest.source) continue;
        for (const auto& fmt : src.formats) {
            if (fmt.format_version != closest.format_version) continue;
            for (const auto& cl : fmt.fingerprint) {
                if (cl.kind == FingerprintClause::Kind::tailwind_config_token)
                    for (const auto& tok : cl.any_of) known.insert(tok);
            }
        }
    }
    for (const auto& tok : snap.tailwind_tokens) {
        if (known.count(tok) == 0)
            r.additions.push_back(tok);
    }
    // Cap suggestions so the output stays human-readable.
    if (r.additions.size() > 20) r.additions.resize(20);
    return r;
}

std::string render_new_format_json(const NewFormatReport& r) {
    std::ostringstream o;
    o << "{\n";
    o << "  \"candidate-source\": \"" << json_escape(r.candidate_source) << "\",\n";
    o << "  \"candidate-format-version\": \"" << json_escape(r.candidate_format_version) << "\",\n";
    o << "  \"fingerprint-additions\": [";
    if (!r.additions.empty()) {
        o << "\n    {\"kind\": \"tailwind-config-token\", \"any-of\": [";
        for (size_t i = 0; i < r.additions.size(); ++i) {
            if (i) o << ", ";
            o << "\"" << json_escape(r.additions[i]) << "\"";
        }
        o << "]}\n  ";
    }
    o << "],\n";
    o << "  \"fingerprint-removals\": [";
    if (!r.removals.empty()) {
        o << "\n    ";
        for (size_t i = 0; i < r.removals.size(); ++i) {
            if (i) o << ", ";
            o << "\"" << json_escape(r.removals[i]) << "\"";
        }
        o << "\n  ";
    }
    o << "],\n";
    o << "  \"based-on\": {\"source\": \"" << json_escape(r.based_on_source)
      << "\", \"format-version\": \"" << json_escape(r.based_on_format_version) << "\"}\n";
    o << "}\n";
    return o.str();
}

}  // namespace pulp::import_detect
