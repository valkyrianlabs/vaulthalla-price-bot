// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/html.hpp"

#include "pricebot/parse/text.hpp"
#include "pricebot/parser.hpp"

#include <gumbo.h>

#include <csetjmp>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace vh::pricebot::parse {

namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);
// Reading tables: at most this many node visits and this many bytes of cell text. A real pricing page needs a few
// thousand of each; nested tables multiply both (a cell's text includes its nested cells').
constexpr std::size_t kMaxTableWork = 64u * 1024 * 1024;
constexpr std::size_t kMaxTableText = 64u * 1024 * 1024;

// Gumbo's allocator: every block is linked into a list, so the whole tree can be freed in one loop instead of by
// gumbo_destroy_output's recursion (which deep nesting would turn into a stack overflow), and live memory is capped.
// When the cap is reached or malloc fails, the parse is abandoned by longjmp back to guarded_parse(); only Gumbo's C
// frames lie between, so no destructor is skipped, and the list still owns every block.
struct Arena {
    struct alignas(std::max_align_t) Header {
        Header* prev;
        Header* next;
        std::size_t size;
    };

    Header* head{nullptr};
    std::size_t live{0};
    std::size_t limit{kMaxParserMemory};
    std::jmp_buf* escape{nullptr};

    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    ~Arena() { release(); }

    void release() {
        while (head != nullptr) {
            Header* next = head->next;
            std::free(head);
            head = next;
        }
        live = 0;
    }
};

void* arena_allocate(void* userdata, std::size_t size) {
    auto* arena = static_cast<Arena*>(userdata);
    if (size > arena->limit - arena->live || size > static_cast<std::size_t>(-1) - sizeof(Arena::Header))
        std::longjmp(*arena->escape, 1);
    auto* header = static_cast<Arena::Header*>(std::malloc(sizeof(Arena::Header) + size));
    if (header == nullptr) std::longjmp(*arena->escape, 1);
    header->prev = nullptr;
    header->next = arena->head;
    header->size = size;
    if (arena->head != nullptr) arena->head->prev = header;
    arena->head = header;
    arena->live += size;
    return header + 1;
}

void arena_deallocate(void* userdata, void* pointer) {
    if (pointer == nullptr) return;
    auto* arena = static_cast<Arena*>(userdata);
    auto* header = static_cast<Arena::Header*>(pointer) - 1;
    if (header->prev != nullptr)
        header->prev->next = header->next;
    else
        arena->head = header->next;
    if (header->next != nullptr) header->next->prev = header->prev;
    arena->live -= header->size;
    std::free(header);
}

// Runs Gumbo with the arena; nullptr if the arena gave up. Nothing with a destructor lives in this frame.
GumboOutput* guarded_parse(Arena& arena, const GumboOptions& options, const char* data, std::size_t size) {
    std::jmp_buf escape;
    arena.escape = &escape;
    if (setjmp(escape) != 0) return nullptr;
    return gumbo_parse_with_options(&options, data, size);
}

// BeautifulSoup gives strings inside these elements their own classes, which get_text() skips (bs4's
// HTMLTreeBuilder.DEFAULT_STRING_CONTAINERS).
bool hides_text(GumboTag tag) {
    return tag == GUMBO_TAG_SCRIPT || tag == GUMBO_TAG_STYLE || tag == GUMBO_TAG_TEMPLATE || tag == GUMBO_TAG_RT ||
           tag == GUMBO_TAG_RP;
}

const GumboVector* children_of(const GumboNode* node) {
    switch (node->type) {
        case GUMBO_NODE_DOCUMENT:
            return &node->v.document.children;
        case GUMBO_NODE_ELEMENT:
        case GUMBO_NODE_TEMPLATE:
            return &node->v.element.children;
        default:
            return nullptr;
    }
}

// The bytes Gumbo parses: no leading byte order mark (lxml drops it), NUL as U+FFFD (lxml keeps it as U+FFFD where
// the HTML5 tree builder would drop it), invalid UTF-8 as U+FFFD (Gumbo would do the same).
std::string prepare(std::string_view payload) {
    if (payload.substr(0, 3) == "\xEF\xBB\xBF") payload.remove_prefix(3);
    std::string out;
    out.reserve(payload.size());
    for (const char c : payload) {
        if (c == '\0')
            out += "\xEF\xBF\xBD";
        else
            out += c;
    }
    return text::decode_utf8_replace(out);
}

GumboOptions gumbo_options(Arena& arena, GumboTag fragment_context) {
    GumboOptions options = kGumboDefaultOptions;
    options.allocator = &arena_allocate;
    options.deallocator = &arena_deallocate;
    options.userdata = &arena;
    options.max_errors = 0;  // parse errors are not used; do not record them
    options.fragment_context = fragment_context;
    options.fragment_namespace = GUMBO_NAMESPACE_HTML;
    return options;
}

// Elements whose content the tokenizer reads as text, where "<td>" is literal: no tag can hide in their text.
bool is_raw_text(GumboTag tag) {
    return tag == GUMBO_TAG_TITLE || tag == GUMBO_TAG_TEXTAREA || tag == GUMBO_TAG_STYLE || tag == GUMBO_TAG_SCRIPT ||
           tag == GUMBO_TAG_XMP || tag == GUMBO_TAG_IFRAME || tag == GUMBO_TAG_NOEMBED || tag == GUMBO_TAG_NOFRAMES ||
           tag == GUMBO_TAG_PLAINTEXT;
}

bool is_ascii_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_html_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

// The source of a text run cut at the tags inside it where lxml starts a new string but the HTML5 tree builder kept
// one text node: start tags it ignored (stray <td>, <tr>, <caption>, a nested <form>, ...) except <html>, <body> and
// <head>, which lxml ignores too, and the end tags </body> and </html>. Empty when there is no such tag. In a text
// run's source (data state) every "<" before a letter opens a tag.
std::vector<std::string_view> cut_source(std::string_view source) {
    std::vector<std::string_view> pieces;
    std::size_t piece_start = 0;
    std::size_t i = 0;
    while ((i = source.find('<', i)) != std::string_view::npos) {
        std::size_t j = i + 1;
        const bool end_tag = j < source.size() && source[j] == '/';
        if (end_tag) ++j;
        if (j >= source.size() || !is_ascii_alpha(source[j])) {
            ++i;
            continue;
        }
        std::size_t name_end = j;
        while (name_end < source.size() && !is_html_space(source[name_end]) && source[name_end] != '/' && source[name_end] != '>')
            ++name_end;
        std::string name(source.substr(j, name_end - j));
        for (char& c : name)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        // The tag ends at the first ">" outside a quoted attribute value.
        std::size_t k = name_end;
        while (k < source.size() && source[k] != '>') {
            if (source[k] != '=') {
                ++k;
                continue;
            }
            ++k;
            while (k < source.size() && is_html_space(source[k])) ++k;
            if (k < source.size() && (source[k] == '"' || source[k] == '\'')) {
                const std::size_t close = source.find(source[k], k + 1);
                k = close == std::string_view::npos ? source.size() : close + 1;
            }
        }
        if (k >= source.size()) break;
        const bool cuts = end_tag ? (name == "body" || name == "html") : (name != "html" && name != "body" && name != "head");
        if (cuts) {
            pieces.push_back(source.substr(piece_start, i - piece_start));
            piece_start = k + 1;
        }
        i = k + 1;
    }
    if (pieces.empty()) return {};
    pieces.push_back(source.substr(piece_start));
    return pieces;
}

// The text Gumbo makes of a piece of source on its own (character references decoded, newlines normalized).
std::string fragment_text(std::string_view source) {
    Arena arena;
    const GumboOutput* output = guarded_parse(arena, gumbo_options(arena, GUMBO_TAG_DIV), source.data(), source.size());
    if (output == nullptr || output->root == nullptr) return {};
    std::string out;
    std::vector<const GumboNode*> pending{output->root};
    while (!pending.empty()) {
        const GumboNode* node = pending.back();
        pending.pop_back();
        if ((node->type == GUMBO_NODE_TEXT || node->type == GUMBO_NODE_WHITESPACE) && node->v.text.text != nullptr) {
            out += node->v.text.text;
            continue;
        }
        const GumboVector* children = children_of(node);
        if (children == nullptr) continue;
        for (unsigned int i = children->length; i-- > 0;) pending.push_back(static_cast<const GumboNode*>(children->data[i]));
    }
    return out;
}

// A Gumbo text node's text in the strings lxml would make of it: one piece unless cut_source() finds tags in its
// source. Empty (use the node as it is) when there is nothing to cut or the pieces do not add up to the node's text
// (Gumbo merged it with an earlier run, or its source span is not what was read).
std::vector<std::string> split_at_ignored_tags(std::string_view input, const GumboText& node) {
    const char* data = node.original_text.data;
    const std::size_t length = node.original_text.length;
    if (data == nullptr || data < input.data() || length > input.size() ||
        static_cast<std::size_t>(data - input.data()) > input.size() - length)
        return {};
    const std::vector<std::string_view> source = cut_source(std::string_view(data, length));
    if (source.empty()) return {};
    std::vector<std::string> pieces;
    std::string joined;
    for (const std::string_view piece : source) {
        pieces.push_back(fragment_text(piece));
        joined += pieces.back();
    }
    if (joined != node.text) return {};
    return pieces;
}

}  // namespace

HtmlDocument HtmlDocument::parse(std::string_view payload, std::size_t memory_limit) {
    if (payload.size() > kMaxHtmlBytes) {
        throw ParseError::value_error("HTML page of " + std::to_string(payload.size()) + " bytes exceeds the " +
                                      std::to_string(kMaxHtmlBytes) + "-byte limit");
    }
    const std::string input = prepare(payload);

    Arena arena;
    arena.limit = memory_limit;
    const GumboOutput* output = guarded_parse(arena, gumbo_options(arena, GUMBO_TAG_LAST), input.data(), input.size());
    if (output == nullptr || output->document == nullptr)
        throw ParseError::value_error("HTML page exceeds the parser's " + std::to_string(memory_limit) + "-byte memory limit");

    HtmlDocument doc;
    // BeautifulSoup's strings: text between element boundaries (and comments). Consecutive Gumbo text runs are joined
    // across the elements the HTML5 tree builder makes from stray end tags (</p>, </br>), which lxml ignores; a Gumbo
    // text run is cut where its source holds a start tag the HTML5 tree builder ignored but lxml opens.
    std::string pending;
    const auto flush = [&] {
        if (pending.empty()) return;
        Node node;
        node.kind = Kind::text;
        node.text = std::move(pending);
        node.subtree_end = doc.nodes_.size() + 1;
        doc.nodes_.push_back(std::move(node));
        pending.clear();
    };

    struct Frame {
        const GumboNode* node;
        unsigned int next_child;
        std::size_t index;  // preorder index, or kNone for the document node
        bool hides_text;
        bool is_table;
        bool transparent;  // made from a stray end tag: no string boundary
    };
    std::vector<Frame> stack{{output->document, 0, kNone, false, false, false}};
    std::vector<std::size_t> tables;
    std::size_t hidden = 0;  // open elements that hide their text
    while (!stack.empty()) {
        Frame& frame = stack.back();
        const GumboVector* children = children_of(frame.node);
        if (children == nullptr || frame.next_child >= children->length) {
            if (!frame.transparent) flush();
            if (frame.index != kNone) doc.nodes_[frame.index].subtree_end = doc.nodes_.size();
            if (frame.is_table) tables.pop_back();
            if (frame.hides_text) --hidden;
            stack.pop_back();
            continue;
        }
        const auto* child = static_cast<const GumboNode*>(children->data[frame.next_child++]);
        if (child == nullptr) continue;
        switch (child->type) {
            case GUMBO_NODE_ELEMENT:
            case GUMBO_NODE_TEMPLATE: {
                const GumboTag tag = child->v.element.tag;
                const bool transparent = (child->parse_flags & GUMBO_INSERTION_CONVERTED_FROM_END_TAG) != 0;
                if (!transparent) flush();
                Node node;
                node.kind = Kind::element;
                node.tag = tag == GUMBO_TAG_TABLE ? Tag::table
                           : tag == GUMBO_TAG_TR  ? Tag::tr
                           : tag == GUMBO_TAG_TD  ? Tag::td
                           : tag == GUMBO_TAG_TH  ? Tag::th
                                                  : Tag::other;
                node.table = tables.empty() ? kNone : tables.back();
                const std::size_t index = doc.nodes_.size();
                doc.nodes_.push_back(std::move(node));
                const bool hides = hides_text(tag);
                const bool is_table = tag == GUMBO_TAG_TABLE;
                if (hides) ++hidden;
                if (is_table) tables.push_back(index);
                stack.push_back({child, 0, index, hides, is_table, transparent});  // invalidates `frame`
                break;
            }
            case GUMBO_NODE_TEXT:
            case GUMBO_NODE_WHITESPACE: {
                if (hidden > 0 || child->v.text.text == nullptr) break;
                const GumboNode* parent = child->parent;
                const bool raw = parent != nullptr && parent->type == GUMBO_NODE_ELEMENT && is_raw_text(parent->v.element.tag);
                const std::vector<std::string> pieces =
                    raw ? std::vector<std::string>{} : split_at_ignored_tags(input, child->v.text);
                if (pieces.empty()) {
                    pending += child->v.text.text;
                    break;
                }
                for (std::size_t i = 0; i < pieces.size(); ++i) {
                    if (i > 0) flush();
                    pending += pieces[i];
                }
                break;
            }
            default:
                // Comments end a string (BeautifulSoup flushes its text at each one); CDATA too (lxml drops it).
                flush();
                break;
        }
    }
    flush();
    return doc;  // the arena frees Gumbo's tree
}

std::string HtmlDocument::subtree_text(std::size_t index, std::string_view separator) const {
    std::string out;
    bool first = true;
    const std::size_t end = nodes_[index].subtree_end;
    for (std::size_t i = index; i < end && i < nodes_.size(); ++i) {
        if (nodes_[i].kind != Kind::text) continue;
        const std::string_view stripped = text::strip(nodes_[i].text);
        if (stripped.empty()) continue;
        if (!first) out += separator;
        out += stripped;
        first = false;
    }
    return out;
}

std::string HtmlDocument::text() const {
    std::string out;
    bool first = true;
    for (const Node& node : nodes_) {
        if (node.kind != Kind::text) continue;
        const std::string_view stripped = text::strip(node.text);
        if (stripped.empty()) continue;
        if (!first) out += '\n';
        out += stripped;
        first = false;
    }
    return out;
}

std::string HtmlDocument::cell_text(std::size_t index) const {
    return std::string(text::strip(text::collapse_whitespace(subtree_text(index, " "))));
}

std::vector<HtmlTable> HtmlDocument::tables() const {
    std::size_t work = 0;
    std::size_t produced = 0;
    const auto spend = [&](std::size_t visits) {
        work += visits;
        if (work > kMaxTableWork) throw ParseError::value_error("HTML page has too many nested tables to read");
    };
    // The text of every <td>/<th> in the subtree at `index`, nested ones included (tag.find_all(["td", "th"])).
    const auto cells_of = [&](std::size_t index) {
        std::vector<std::string> cells;
        const std::size_t end = nodes_[index].subtree_end;
        spend(end - index);
        for (std::size_t i = index + 1; i < end; ++i) {
            if (nodes_[i].tag != Tag::td && nodes_[i].tag != Tag::th) continue;
            spend(nodes_[i].subtree_end - i);
            cells.push_back(cell_text(i));
            produced += cells.back().size();
            if (produced > kMaxTableText) throw ParseError::value_error("HTML page has too much table text to read");
        }
        return cells;
    };

    std::vector<HtmlTable> out;
    for (std::size_t t = 0; t < nodes_.size(); ++t) {
        if (nodes_[t].kind != Kind::element || nodes_[t].tag != Tag::table) continue;
        const std::size_t end = nodes_[t].subtree_end;
        // The header row: the table's first <tr> descendant (table.find("tr")).
        std::size_t header = kNone;
        for (std::size_t i = t + 1; i < end; ++i) {
            if (nodes_[i].tag == Tag::tr) {
                header = i;
                break;
            }
        }
        spend(end - t);
        if (header == kNone) continue;
        HtmlTable table;
        table.headers = cells_of(header);
        // Every later <tr> whose nearest <table> is this one (header_row.find_all_next("tr") filtered by
        // find_parent("table")): all of them lie inside the table.
        for (std::size_t i = header + 1; i < end; ++i) {
            if (nodes_[i].tag != Tag::tr || nodes_[i].table != t) continue;
            std::vector<std::string> cells = cells_of(i);
            if (cells.size() < 2) continue;
            std::string label = text::lower(cells.front());
            table.rows.emplace(std::move(label), std::move(cells));  // the first row with a label wins
        }
        out.push_back(std::move(table));
    }
    return out;
}

std::size_t HtmlTable::column(std::string_view header) const {
    const std::string wanted = text::lower(header);
    for (std::size_t i = 0; i < headers.size(); ++i)
        if (text::lower(headers[i]) == wanted) return i;
    throw ParseError::value_error("table has no " + text::repr(header) + " column (columns: " + text::repr(headers) + ")");
}

const std::string& HtmlTable::cell(std::string_view row_label, std::string_view header) const {
    const auto row = rows.find(text::lower(row_label));
    if (row == rows.end()) throw ParseError::value_error("table has no " + text::repr(row_label) + " row");
    const std::size_t index = column(header);
    if (index >= row->second.size())
        throw ParseError::value_error("table row " + text::repr(row_label) + " has no " + text::repr(header) + " cell");
    return row->second[index];
}

}  // namespace vh::pricebot::parse
