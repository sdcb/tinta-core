#include "test_harness.h"
#include "mermaid.h"
#include "mermaid_ext.h"

#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {
TintaTestContext *test_context = nullptr;
void check(bool condition, const char *message) {
    test_context->check(condition, message);
}

TintaMermaidParseResult parse(const char *source) {
    return tinta_mermaid_parse(source, std::strlen(source));
}

void testStyledFlowchart() {
    const char *source = R"(flowchart TB
classDef start fill:#fff7ed,stroke:#f97316,color:#7c2d12,stroke-width:2px;
Start["Begin<br/>enrollment"]:::start --> Choice{"Assigned?"}
Choice -->|Yes| Done["Complete"]
Choice -->|No| Retry(["Retry"])
)";
    auto result = parse(source);
    check(result.success, "styled flowchart parses");
    if (result.success) {
        check(result.diagram.direction == TINTA_MERMAID_TOP_TO_BOTTOM, "TB direction");
        check(result.diagram.node_count == 4, "all nodes parsed");
        check(result.diagram.edge_count == 3, "all edges parsed");
        const auto *start = tinta_mermaid_find_node(&result.diagram, "Start");
        const auto *choice = tinta_mermaid_find_node(&result.diagram, "Choice");
        const auto *retry = tinta_mermaid_find_node(&result.diagram, "Retry");
        check(start && std::strcmp(start->label, "Begin\nenrollment") == 0, "HTML breaks");
        check(start && std::strcmp(start->class_name, "start") == 0, "node class");
        check(choice && choice->shape == TINTA_MERMAID_DIAMOND, "diamond shape");
        check(retry && retry->shape == TINTA_MERMAID_STADIUM, "stadium shape");
        const auto *style = tinta_mermaid_find_class_style(&result.diagram, "start");
        check(style && style->has_fill && style->fill.rgb == 0xFFF7ED, "class fill");
        check(style && style->has_stroke_width && style->stroke_width == 2.0f, "stroke width");
        check(std::strcmp(result.diagram.edges[1].label, "Yes") == 0, "edge label");
    }
    tinta_mermaid_parse_result_destroy(&result);
}

void testAliasesChainingAndLayout() {
    auto result = parse("graph LR\nA --> B --> C\nclass A,B emphasized\nstyle C fill:#abc,stroke:#123456\n");
    check(result.success, "graph alias parses");
    if (result.success) {
        check(result.diagram.node_count == 3, "chained nodes");
        check(result.diagram.edge_count == 2, "chained edges");
        const auto *c = tinta_mermaid_find_node(&result.diagram, "C");
        check(c && c->style.has_fill && c->style.fill.rgb == 0xAABBCC, "short color");
        std::vector<TintaMermaidSize> sizes(result.diagram.node_count, {100.0f, 50.0f});
        auto layout = tinta_mermaid_layout(&result.diagram,
            sizes.data(), sizes.size(), nullptr, 0, 1.0f, 20.0f, 40.0f);
        check(layout.node_count == 3, "layout node count");
        check(layout.nodes[0].right < layout.nodes[1].left, "LR target right of source");
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&result);
}

void testSpecialCases() {
    auto unsupported = parse("sequenceDiagram\nAlice->>Bob: Hello\n");
    check(!unsupported.success && unsupported.error_line == 1, "unsupported diagram rejected");
    tinta_mermaid_parse_result_destroy(&unsupported);

    auto semicolon = parse("\xEF\xBB\xBF" "flowchart LR; A[\"One; still one label\"] -->|Yes; still yes| B; B --> C;");
    check(semicolon.success, "BOM and semicolon statements");
    if (semicolon.success) {
        check(semicolon.diagram.node_count == 3, "semicolon nodes");
        check(std::strcmp(semicolon.diagram.edges[0].label, "Yes; still yes") == 0, "semicolon label");
    }
    tinta_mermaid_parse_result_destroy(&semicolon);

    auto cyclic = parse("flowchart TB\nA --> B\nB --> A\nA --> A\n");
    check(cyclic.success, "cyclic parses");
    if (cyclic.success) {
        std::vector<TintaMermaidSize> sizes(cyclic.diagram.node_count, {100.0f, 50.0f});
        auto layout = tinta_mermaid_layout(&cyclic.diagram,
            sizes.data(), sizes.size(), nullptr, 0, 1.0f, 20.0f, 40.0f);
        check(layout.node_count == 2, "cyclic layout nodes");
        check(layout.nodes[0].bottom < layout.nodes[1].top,
              "cyclic ranks do not overlap");
        check(layout.edge_count == cyclic.diagram.edge_count &&
                  layout.point_count >= cyclic.diagram.edge_count * 4,
              "cyclic layout returns edge routes");
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&cyclic);

    auto newline = parse("graph TD\nBG[background thread\\nengine.stop] --> TK[main]\n");
    const auto *bg = newline.success ? tinta_mermaid_find_node(&newline.diagram, "BG") : nullptr;
    check(bg && std::strcmp(bg->label, "background thread\nengine.stop") == 0, "literal newline");
    tinta_mermaid_parse_result_destroy(&newline);

    auto attributes = parse("flowchart TD\nA@{ shape: rounded, label: \"Fancy\" } --> B[Plain]\n");
    check(!attributes.success, "v11 attributes rejected");
    tinta_mermaid_parse_result_destroy(&attributes);

    auto node_limited = tinta_mermaid_parse_limited(
        "flowchart LR\nA --> B\n", std::strlen("flowchart LR\nA --> B\n"),
        1, 10);
    check(!node_limited.success, "Mermaid node limit is enforced during parsing");
    tinta_mermaid_parse_result_destroy(&node_limited);

    auto edge_limited = tinta_mermaid_parse_limited(
        "flowchart LR\nA --> B\nB --> C\n",
        std::strlen("flowchart LR\nA --> B\nB --> C\n"), 10, 1);
    check(!edge_limited.success, "Mermaid edge limit is enforced during parsing");
    tinta_mermaid_parse_result_destroy(&edge_limited);
}

void testSubgraphs() {
    const char *source = R"(flowchart LR
outside --> cluster
subgraph cluster [Outer Group]
  direction TB
  A --> inner
  subgraph inner [Inner Group]
    direction RL
    B --> C
  end
  A --> B
end
cluster --> done
style cluster fill:#112233,stroke:#abcdef,stroke-width:2px
class inner grouped
classDef grouped fill:#223344,color:#ffffff
)";
    auto result = parse(source);
    check(result.success, "nested subgraphs parse");
    if (!result.success)
        std::cerr << "  subgraph parse error line " << result.error_line
                  << ": " << (result.error ? result.error : "unknown") << '\n';
    if (result.success) {
        check(result.diagram.subgraph_count == 2, "nested subgraph count");
        check(result.diagram.node_count == 5, "subgraph member node count");
        check(result.diagram.edge_count == 5, "subgraph endpoint edges resolve");
        const auto *outer = tinta_mermaid_find_subgraph(&result.diagram, "cluster");
        const auto *inner = tinta_mermaid_find_subgraph(&result.diagram, "inner");
        check(outer && std::strcmp(outer->label, "Outer Group") == 0 &&
                  outer->has_direction &&
                  outer->direction == TINTA_MERMAID_TOP_TO_BOTTOM,
              "explicit subgraph title and direction");
        check(inner && inner->parent_subgraph == 0 &&
                  inner->has_direction &&
                  inner->direction == TINTA_MERMAID_RIGHT_TO_LEFT,
              "nested subgraph direction");
        check(outer && outer->style.has_fill &&
                  outer->style.fill.rgb == 0x112233 &&
                  outer->style.has_stroke_width &&
                  outer->style.stroke_width == 2.0f,
              "subgraph direct style");
        check(inner && std::strcmp(inner->class_name, "grouped") == 0,
              "subgraph class assignment");
        check(result.diagram.edges[0].to_subgraph &&
                  result.diagram.edges[0].to == 0 &&
                  result.diagram.edges[4].from_subgraph,
              "forward and trailing subgraph endpoints resolve");

        std::vector<TintaMermaidSize> node_sizes(
            result.diagram.node_count, {100.0f, 52.0f});
        std::vector<TintaMermaidSize> title_sizes(
            result.diagram.subgraph_count, {100.0f, 20.0f});
        auto layout = tinta_mermaid_layout(&result.diagram,
            node_sizes.data(), node_sizes.size(),
            title_sizes.data(), title_sizes.size(),
            1.0f, 32.0f, 78.0f);
        check(layout.node_count == result.diagram.node_count &&
                  layout.subgraph_count == 2,
              "hierarchical subgraph layout completes");
        if (layout.subgraph_count == 2) {
            const auto &outer_box = layout.subgraphs[0];
            const auto &inner_box = layout.subgraphs[1];
            const auto *a = tinta_mermaid_find_node(&result.diagram, "A");
            const auto *b = tinta_mermaid_find_node(&result.diagram, "B");
            const auto *c = tinta_mermaid_find_node(&result.diagram, "C");
            size_t ai = static_cast<size_t>(a - result.diagram.nodes);
            size_t bi = static_cast<size_t>(b - result.diagram.nodes);
            size_t ci = static_cast<size_t>(c - result.diagram.nodes);
            check(inner_box.left >= outer_box.left + 20.0f &&
                      inner_box.right <= outer_box.right - 20.0f &&
                      inner_box.top >= outer_box.top + 36.0f &&
                      inner_box.bottom <= outer_box.bottom - 20.0f,
                  "nested group stays inside parent padding");
            check(layout.nodes[ai].bottom < inner_box.top,
                  "outer TB direction places A above inner group");
            check(layout.nodes[bi].bottom < layout.nodes[ci].top,
                  "inner group with member external links inherits parent direction");
            check(layout.edge_count == result.diagram.edge_count,
                  "Subgraph layout returns a route for every edge");
            for (size_t edge = 0; edge < layout.edge_count; edge++)
                check(layout.edges[edge].point_count == 4,
                      "ordinary Subgraph edges use one cubic segment");
        }
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&result);

    auto empty = parse("flowchart TB\nsubgraph empty [Nothing here]\nend\n");
    check(empty.success && empty.diagram.node_count == 0 &&
              empty.diagram.subgraph_count == 1,
          "empty subgraph is valid");
    tinta_mermaid_parse_result_destroy(&empty);

    auto titles = parse(
        "flowchart TB\nsubgraph compact[Compact title]\nend\n"
        "subgraph \"Generated title\"\nend\n");
    check(titles.success && titles.diagram.subgraph_count == 2 &&
              std::strcmp(titles.diagram.subgraphs[0].id, "compact") == 0 &&
              std::strcmp(titles.diagram.subgraphs[0].label,
                          "Compact title") == 0 &&
              std::strcmp(titles.diagram.subgraphs[1].label,
                          "Generated title") == 0,
          "compact IDs and quoted implicit titles parse");
    tinta_mermaid_parse_result_destroy(&titles);

    auto membership = parse(
        "flowchart TB\nsubgraph one\nA[First]\nend\n"
        "subgraph two\nA[Second]\nend\n");
    check(!membership.success, "node cannot belong to two subgraphs");
    tinta_mermaid_parse_result_destroy(&membership);

    auto conflict = parse(
        "flowchart TB\ng[Node]\nsubgraph g [Group]\nend\n");
    check(!conflict.success, "node and subgraph IDs cannot conflict");
    tinta_mermaid_parse_result_destroy(&conflict);

    const char *limited_source =
        "flowchart TB\nsubgraph one\nA\nend\n";
    auto limited = tinta_mermaid_parse_limited(
        limited_source, std::strlen(limited_source), 1, 10);
    check(!limited.success, "subgraphs count toward Mermaid node limit");
    tinta_mermaid_parse_result_destroy(&limited);

    auto isolated = parse(
        "flowchart TB\nsubgraph group [Independent]\n"
        "direction RL\nA --> B\nend\noutside --> group\n");
    check(isolated.success, "isolated local-direction Subgraph parses");
    if (isolated.success) {
        std::vector<TintaMermaidSize> node_sizes(
            isolated.diagram.node_count, {100.0f, 52.0f});
        std::vector<TintaMermaidSize> title_sizes(
            isolated.diagram.subgraph_count, {100.0f, 20.0f});
        auto layout = tinta_mermaid_layout(&isolated.diagram,
            node_sizes.data(), node_sizes.size(), title_sizes.data(),
            title_sizes.size(), 1.0f, 32.0f, 78.0f);
        const auto *a = tinta_mermaid_find_node(&isolated.diagram, "A");
        const auto *b = tinta_mermaid_find_node(&isolated.diagram, "B");
        size_t ai = static_cast<size_t>(a - isolated.diagram.nodes);
        size_t bi = static_cast<size_t>(b - isolated.diagram.nodes);
        check(layout.nodes[ai].left > layout.nodes[bi].right,
              "container-only external edge preserves local RL direction");
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&isolated);

    auto pipeline = parse(R"(flowchart LR
A[Markdown source] --> pipeline --> F[Win32 control]
subgraph pipeline [Tinta Core pipeline]
  direction TB
  B{Feature} --> renderers
  subgraph renderers [Renderers]
    direction RL
    C{{Code and table}}
    D((Remote image))
    E[Mermaid renderer]
  end
  B --> C
  B --> D
  B --> E
end
C --> F
D --> F
E --> F
)" );
    check(pipeline.success, "official-compatible pipeline fixture parses");
    if (pipeline.success) {
        std::vector<TintaMermaidSize> node_sizes(
            pipeline.diagram.node_count, {120.0f, 52.0f});
        std::vector<TintaMermaidSize> title_sizes(
            pipeline.diagram.subgraph_count, {140.0f, 20.0f});
        auto layout = tinta_mermaid_layout(&pipeline.diagram,
            node_sizes.data(), node_sizes.size(), title_sizes.data(),
            title_sizes.size(), 1.0f, 32.0f, 78.0f);
        auto node_index = [&](const char *id) {
            return static_cast<size_t>(
                tinta_mermaid_find_node(&pipeline.diagram, id) -
                pipeline.diagram.nodes);
        };
        const auto *pipeline_group =
            tinta_mermaid_find_subgraph(&pipeline.diagram, "pipeline");
        const auto *renderer_group =
            tinta_mermaid_find_subgraph(&pipeline.diagram, "renderers");
        size_t pipeline_index = static_cast<size_t>(
            pipeline_group - pipeline.diagram.subgraphs);
        size_t renderer_index = static_cast<size_t>(
            renderer_group - pipeline.diagram.subgraphs);
        size_t a = node_index("A"), b = node_index("B"), c = node_index("C");
        size_t d = node_index("D"), e = node_index("E"), f = node_index("F");
        check(layout.nodes[a].right < layout.subgraphs[pipeline_index].left &&
                  layout.subgraphs[pipeline_index].right < layout.nodes[f].left,
              "pipeline group participates in the root LR flow");
        check(layout.nodes[b].right < layout.subgraphs[renderer_index].left,
              "external pipeline links place Feature left of Renderers");
        check(layout.nodes[c].top < layout.nodes[d].top &&
                  layout.nodes[d].top < layout.nodes[e].top,
              "renderer nodes share one inherited LR rank vertically");
        check(layout.edge_count == pipeline.diagram.edge_count,
              "pipeline fixture emits all cubic edge routes");
        for (size_t edge = 0; edge < layout.edge_count; edge++)
            check(layout.edges[edge].point_count == 4,
                  "pipeline fixture avoids multi-bend edge routes");
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&pipeline);

    std::string large = "flowchart LR\n";
    for (int i = 0; i < 600; i++)
        large += "N" + std::to_string(i) + " --> N" +
                 std::to_string(i + 1) + "\n";
    auto large_graph = tinta_mermaid_parse(large.c_str(), large.size());
    check(large_graph.success, "large Mermaid route fixture parses");
    if (large_graph.success) {
        std::vector<TintaMermaidSize> sizes(
            large_graph.diagram.node_count, {24.0f, 18.0f});
        auto layout = tinta_mermaid_layout(&large_graph.diagram,
            sizes.data(), sizes.size(), nullptr, 0,
            1.0f, 8.0f, 16.0f);
        check(layout.edge_count == large_graph.diagram.edge_count &&
                  layout.point_count == layout.edge_count * 4,
              "large graphs keep a bounded four-point route per edge");
        tinta_mermaid_layout_destroy(&layout);
    }
    tinta_mermaid_parse_result_destroy(&large_graph);

    std::string deep = "flowchart TB\n";
    for (int i = 0; i < 65; i++)
        deep += "subgraph group" + std::to_string(i) + "\n";
    deep += "A\n";
    for (int i = 0; i < 65; i++) deep += "end\n";
    auto nested_limit = tinta_mermaid_parse(deep.c_str(), deep.size());
    check(!nested_limit.success,
          "Subgraph nesting depth is limited to 64");
    tinta_mermaid_parse_result_destroy(&nested_limit);
}
}

TintaMermaidExtSize fake_ext_measure(void *, const char *utf8, size_t len,
                                     const TintaMermaidTextStyle *,
                                     float) {
    TintaMermaidExtSize size;
    size.w = (float)(len ? len : 1) * 8.0f;
    size.h = 16.0f;
    if (utf8) {
        size_t i;
        for (i = 0; i < len; i++)
            if (utf8[i] == '\n') size.h += 16.0f;
    }
    return size;
}

void testMermaidExt() {
    check(tinta_mermaid_ext_detect("sequenceDiagram\nA->>B: hi\n", 28) ==
              TINTA_MERMAID_EXT_SEQUENCE,
          "sequence keyword is detected");
    check(tinta_mermaid_ext_detect("pie title T\n\"A\" : 1\n", 20) ==
              TINTA_MERMAID_EXT_PIE,
          "pie keyword is detected");
    check(tinta_mermaid_ext_detect("classDiagram\nClass\n", 19) ==
              TINTA_MERMAID_EXT_CLASS,
          "class keyword is detected");
    check(tinta_mermaid_ext_detect("gantt\ntitle Plan\n", 17) ==
              TINTA_MERMAID_EXT_GANTT,
          "gantt keyword is detected");
    check(tinta_mermaid_ext_detect("mindmap\nroot\n", 13) ==
              TINTA_MERMAID_EXT_MINDMAP,
          "mindmap keyword is detected");
    check(tinta_mermaid_ext_detect("sankey-beta\nA,B,1\n", 18) ==
              TINTA_MERMAID_EXT_SANKEY,
          "sankey keyword is detected");
    check(tinta_mermaid_ext_detect("c4context\n", 10) == TINTA_MERMAID_EXT_C4,
          "c4 keyword is detected");
    check(tinta_mermaid_ext_detect("flowchart LR\nA-->B\n", 19) ==
              TINTA_MERMAID_EXT_FLOWCHART,
          "flowchart stays on the original engine");

    const char *pie = "pie showData title Shares\n\"Alpha\" : 40\n\"Beta\" : 60\n";
    TintaMermaidBuilt built = tinta_mermaid_ext_build(
        TINTA_MERMAID_EXT_PIE, pie, strlen(pie), fake_ext_measure, nullptr, 1.0f);
    check(built.ok && built.width > 0 && built.height > 0 &&
              built.prim_count >= 2,
          "pie builds primitives");
    tinta_mermaid_built_destroy(&built);

    const char *seq =
        "sequenceDiagram\nAlice->>Bob: Hello\nBob-->>Alice: Hi\n";
    built = tinta_mermaid_ext_build(TINTA_MERMAID_EXT_SEQUENCE, seq,
                                    strlen(seq), fake_ext_measure, nullptr,
                                    1.0f);
    check(built.ok && built.prim_count >= 4, "sequence builds primitives");
    tinta_mermaid_built_destroy(&built);

    const char *bad = "sequenceDiagram\nnot-a-real-statement\n";
    built = tinta_mermaid_ext_build(TINTA_MERMAID_EXT_SEQUENCE, bad,
                                    strlen(bad), fake_ext_measure, nullptr,
                                    1.0f);
    check(!built.ok, "unknown sequence statements fail closed");
    tinta_mermaid_built_destroy(&built);
}

void run_mermaid_tests(TintaTestContext &tests) {
    test_context = &tests;
    testStyledFlowchart();
    testAliasesChainingAndLayout();
    testSpecialCases();
    testSubgraphs();
    testMermaidExt();
}
