// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

import DocsModel

// Mustache contexts. swift-mustache reads stored properties by name, so the
// field names here are the names templates use.
//
// Text a template tests with `{{#field}}` is optional: swift-mustache treats
// an empty string as true, so "no doc" has to be nil to reach `{{^field}}`.

extension String {
    var nonEmpty: String? { isEmpty ? nil : self }
}

struct NavItem {
    let title: String
    let url: String
}

/// What a page tells search engines and link previews about itself — the
/// `<head>` half of a page, which htmx never swaps and only a full load reads.
struct PageMeta {
    /// Plain text for `<meta name="description">`; nil leaves the tag out and
    /// the search engine picks its own snippet.
    var description: String?
    /// False for pages with nothing worth ranking: search results, a 404, an
    /// API page whose declarations carry no documentation.
    var indexable = true
    /// Site path of the link-preview picture; nil uses `Site.previewImage`.
    var image: String?
}

struct LayoutView {
    let title: String
    let content: String
    let description: String?
    /// Absolute URL of this page, for `rel=canonical` and `og:url`; nil on a
    /// 404, which is not the page at any URL.
    let canonical: String?
    /// Absolute URL of the link-preview picture.
    let image: String
    /// "noindex", or nil for a page search engines may list.
    let robots: String?
    let brand: String
    let modules: [NavItem]
    let articles: [NavItem]
    let guides: [NavItem]
    let query: String
    let styleVersion: String
    let has_articles: Bool

    init(title: String, content: String, meta: PageMeta, canonical: String?, image: String,
         brand: String, modules: [NavItem], articles: [NavItem], guides: [NavItem],
         query: String, styleVersion: String = "") {
        self.styleVersion = styleVersion
        self.title = title
        self.content = content
        description = meta.description
        self.canonical = canonical
        self.image = image
        robots = meta.indexable ? nil : "noindex"
        self.brand = brand
        self.modules = modules
        self.articles = articles
        self.guides = guides
        self.query = query
        has_articles = !articles.isEmpty
    }
}

struct ParamView {
    let name: String
    let type: String?
    let direction: String?
    let doc_html: String
}

/// One declaration: a page's own symbol, or a member listed on it.
struct DeclView {
    let anchor: String
    let kind: String
    let name: String
    let signature: String
    /// highlight.js language of the signature (see web/code.js).
    let code_lang: String
    let doc_html: String?
    let summary_html: String?
    let params: [ParamView]
    let has_params: Bool
    let returns_html: String?
    let location: String?
    /// Set when the member has a page of its own; the listing then links to
    /// it with the summary instead of repeating the whole entry.
    let url: String?

    init(_ s: SymbolRecord, index: DocsIndex, linkToOwnPage: Bool) {
        anchor = index.anchor(of: s.id)
        kind = s.kind
        name = s.name
        signature = s.signature
        code_lang = s.lang == "idl" ? "npidl" : s.lang
        doc_html = s.doc_html.nonEmpty
        summary_html = s.summary_html.nonEmpty
        // Undocumented parameters add a table of names the signature already
        // shows; list them only when at least one says something.
        let ps = s.params ?? []
        params = ps.map {
            ParamView(name: $0.name, type: $0.type, direction: $0.direction, doc_html: $0.doc_html)
        }
        has_params = ps.contains { !$0.doc.isEmpty }
        returns_html = s.returns_html?.nonEmpty
        if let file = s.file {
            location = s.line.map { "\(file):\($0)" } ?? file
        } else {
            location = nil
        }
        url = linkToOwnPage && index.hasPage(s.id) ? index.url(of: s.id) : nil
    }
}

struct MemberGroupView {
    let title: String
    let members: [DeclView]
}

struct Crumb {
    let title: String
    let url: String
}

struct SymbolPageView {
    let lang_title: String
    let title: String
    let kind: String
    let crumbs: [Crumb]
    let decls: [DeclView]
    let groups: [MemberGroupView]

    private static let groupTitles: [String: String] = [
        "constructor": "Constructors", "case": "Cases", "field": "Fields",
        "property": "Properties", "variable": "Variables", "method": "Methods",
        "operator": "Operators", "function": "Functions", "typealias": "Type aliases",
    ]

    init(page: Page, index: DocsIndex) {
        let language = Language.named(page.lang)
        let decls = page.symbolIds.compactMap { index.symbols[$0] }
        lang_title = language.map(Site.title(of:)) ?? page.lang
        title = page.title
        kind = decls.first?.kind ?? ""
        self.decls = decls.map { DeclView($0, index: index, linkToOwnPage: false) }

        // Breadcrumbs: language, then each enclosing namespace or type that
        // has a page of its own.
        var crumbs = [Crumb(title: lang_title, url: "/api/" + page.lang)]
        for n in 1..<max(page.components.count, 1) {
            if let p = index.page(lang: page.lang, components: Array(page.components.prefix(n))) {
                crumbs.append(Crumb(title: p.title, url: index.pageURL(p)))
            } else {
                // A module or namespace: its listing, which the API route
                // serves for any namespace without a page of its own.
                crumbs.append(Crumb(title: page.components[n - 1],
                                    url: "/api/\(page.lang)/" + page.components.prefix(n).joined(separator: "/")))
            }
        }
        self.crumbs = crumbs

        // Members arrive sorted by kind; consecutive kinds with the same
        // heading form one group.
        var groups: [MemberGroupView] = []
        var current: (title: String, members: [DeclView])?
        for decl in decls {
            for m in index.members(of: decl.id) {
                let title = Self.groupTitles[m.kind] ?? "Types"
                let view = DeclView(m, index: index, linkToOwnPage: true)
                if current?.title == title {
                    current!.members.append(view)
                } else {
                    if let c = current { groups.append(MemberGroupView(title: c.title, members: c.members)) }
                    current = (title, [view])
                }
            }
        }
        if let c = current { groups.append(MemberGroupView(title: c.title, members: c.members)) }
        self.groups = groups
    }
}

struct MethodLinkView {
    let name: String
    let url: String
}

struct LangItemView {
    let name: String
    let kind: String
    let summary_html: String?
    let url: String
    let methods: [MethodLinkView]
    let has_methods: Bool
}

struct LangKindGroupView {
    let group_title: String?
    let items: [LangItemView]
}

struct NamespaceView {
    let name: String
    let anchor: String
    let groups: [LangKindGroupView]
}

struct LangView {
    let title: String
    let symbols: Int
    let documented: Int
    let namespaces: [NamespaceView]

    private static let idlKindOrder: [(title: String, kinds: Set<String>)] = [
        ("Interfaces", ["interface"]),
        ("Messages", ["message", "struct"]),
        ("Enums", ["enum"]),
        ("Variants", ["variant"]),
        ("Exceptions", ["exception"]),
    ]

    /// Every namespace of `language`, or the one named `namespace` (a Swift
    /// module).
    init(language: Language, index: DocsIndex, namespace: String? = nil) {
        if let namespace {
            title = namespace
            (symbols, documented) = Site.stats(index, lang: language, namespace: namespace)
        } else {
            title = Site.title(of: language) + " API"
            (symbols, documented) = index.stats(lang: language.id)
        }
        namespaces = index.topLevelPages(lang: language.id)
            .filter { group in
                namespace.map { group.namespace == $0 || group.namespace.hasPrefix($0 + language.separator) } ?? true
            }
            .map { group in
                let items: [LangItemView] = group.pages.compactMap { page in
                    guard let first = page.symbolIds.first.flatMap({ index.symbols[$0] }) else { return nil }
                    // Overloads: the first documented one speaks for the page.
                    let summary = page.symbolIds.lazy
                        .compactMap { index.symbols[$0]?.summary_html }
                        .first { !$0.isEmpty } ?? ""
                    let methods: [MethodLinkView]
                    if language.id == "idl" && first.kind == "interface" {
                        methods = page.symbolIds.flatMap { id in
                            index.members(of: id)
                                .filter { $0.kind == "method" }
                                .compactMap { m in
                                    index.url(of: m.id).map { MethodLinkView(name: m.name, url: $0) }
                                }
                        }
                    } else {
                        methods = []
                    }
                    return LangItemView(name: page.title, kind: first.kind,
                                        summary_html: summary.nonEmpty, url: index.pageURL(page),
                                        methods: methods, has_methods: !methods.isEmpty)
                }
                let groups: [LangKindGroupView]
                if language.id == "idl" {
                    var grouped: [LangKindGroupView] = []
                    var claimed = Set<String>()
                    for bucket in Self.idlKindOrder {
                        claimed.formUnion(bucket.kinds)
                        let matching = items.filter { bucket.kinds.contains($0.kind) }
                        if !matching.isEmpty {
                            grouped.append(LangKindGroupView(group_title: bucket.title, items: matching))
                        }
                    }
                    let rest = items.filter { !claimed.contains($0.kind) }
                    if !rest.isEmpty {
                        grouped.append(LangKindGroupView(group_title: "Other", items: rest))
                    }
                    groups = grouped
                } else {
                    groups = items.isEmpty ? [] : [LangKindGroupView(group_title: nil, items: items)]
                }
                return NamespaceView(
                    name: group.namespace.isEmpty ? "(global)" : group.namespace,
                    anchor: "ns-" + group.namespace.replacingOccurrences(of: language.separator, with: "-"),
                    groups: groups)
            }
    }
}

struct ModuleCard {
    let title: String
    let url: String
    let summary: String?
    let symbols: Int
    let documented: Int
}

struct ArticleCard {
    let title: String
    let summary: String?
    let url: String
}

struct HomeView {
    let modules: [ModuleCard]
    let articles: [ArticleCard]
    let guides: [NavItem]
    let has_articles: Bool

    init(modules: [ModuleCard], articles: [ArticleCard], guides: [NavItem]) {
        self.modules = modules
        self.articles = articles
        self.guides = guides
        has_articles = !articles.isEmpty
    }
}

struct ArticleView {
    let html: String
}

struct GuideView {
    let title: String
    let html: String
    let file: String
    /// The file on GitHub.
    let source: String
}

struct HitView {
    let name: String
    let qualified: String
    let kind: String
    let lang_title: String
    let summary_html: String?
    let url: String
}

struct SearchView {
    let query: String?
    let hits: [HitView]
    let guides: [NavItem]
    let has_results: Bool

    init(query: String, index: DocsIndex, limit: Int) {
        self.query = query.nonEmpty
        hits = index.search(query, limit: limit).map { hit in
            HitView(name: hit.symbol.name, qualified: hit.symbol.qualified,
                    kind: hit.symbol.kind,
                    lang_title: Language.named(hit.symbol.lang).map(Site.title(of:)) ?? hit.symbol.lang,
                    summary_html: hit.symbol.summary_html.nonEmpty, url: hit.url)
        }
        let q = query.trimmingCharacters(in: .whitespaces).lowercased()
        guides = q.isEmpty ? [] : index.guides
            .filter { $0.title.lowercased().contains(q) || $0.slug.lowercased().contains(q) }
            .map { NavItem(title: $0.title, url: "/guide/" + $0.slug) }
        has_results = !hits.isEmpty || !guides.isEmpty
    }
}
