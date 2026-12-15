#pragma once
#include "gfx/renderer.h"
#include "text/text.h"
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include <yoga/Yoga.h>

namespace ui {

class Layout;

struct Hit {
    std::string id;
    Rect rect;
};

// Thin fluent wrapper around a Yoga node. Nodes live in a per-frame arena
// owned by Layout; the UI is rebuilt and laid out every frame
// (immediate-mode style), which keeps widget state trivial.
class Node {
public:
    using Paint = std::function<void(const Rect&)>;

    Node& row()                       { YGNodeStyleSetFlexDirection(yg, YGFlexDirectionRow); return *this; }
    Node& column()                    { YGNodeStyleSetFlexDirection(yg, YGFlexDirectionColumn); return *this; }
    Node& w(float v)                  { YGNodeStyleSetWidth(yg, v); return *this; }
    Node& h(float v)                  { YGNodeStyleSetHeight(yg, v); return *this; }
    Node& size(float a, float b)      { return w(a).h(b); }
    Node& wPct(float v)               { YGNodeStyleSetWidthPercent(yg, v); return *this; }
    Node& hPct(float v)               { YGNodeStyleSetHeightPercent(yg, v); return *this; }
    Node& minW(float v)               { YGNodeStyleSetMinWidth(yg, v); return *this; }
    Node& maxW(float v)               { YGNodeStyleSetMaxWidth(yg, v); return *this; }
    Node& grow(float v = 1)           { YGNodeStyleSetFlexGrow(yg, v); return *this; }
    Node& shrink(float v)             { YGNodeStyleSetFlexShrink(yg, v); return *this; }
    Node& wrap()                      { YGNodeStyleSetFlexWrap(yg, YGWrapWrap); return *this; }
    Node& pad(float v)                { YGNodeStyleSetPadding(yg, YGEdgeAll, v); return *this; }
    Node& pad(float hz, float vt)     {
        YGNodeStyleSetPadding(yg, YGEdgeHorizontal, hz);
        YGNodeStyleSetPadding(yg, YGEdgeVertical, vt);
        return *this;
    }
    Node& padEdge(YGEdge e, float v)  { YGNodeStyleSetPadding(yg, e, v); return *this; }
    Node& margin(YGEdge e, float v)   { YGNodeStyleSetMargin(yg, e, v); return *this; }
    Node& gap(float v)                { YGNodeStyleSetGap(yg, YGGutterAll, v); return *this; }
    Node& gap(float col, float r)     {
        YGNodeStyleSetGap(yg, YGGutterColumn, col);
        YGNodeStyleSetGap(yg, YGGutterRow, r);
        return *this;
    }
    Node& align(YGAlign a)            { YGNodeStyleSetAlignItems(yg, a); return *this; }
    Node& alignSelf(YGAlign a)        { YGNodeStyleSetAlignSelf(yg, a); return *this; }
    Node& alignContent(YGAlign a)     { YGNodeStyleSetAlignContent(yg, a); return *this; }
    Node& justify(YGJustify j)        { YGNodeStyleSetJustifyContent(yg, j); return *this; }
    Node& center()                    { return align(YGAlignCenter).justify(YGJustifyCenter); }
    Node& absolute(float x, float y)  {
        YGNodeStyleSetPositionType(yg, YGPositionTypeAbsolute);
        YGNodeStyleSetPosition(yg, YGEdgeLeft, x);
        YGNodeStyleSetPosition(yg, YGEdgeTop, y);
        return *this;
    }
    // out of the flow, its edges pinned to the parent's: floating().pin(YGEdgeRight, 2).pin(YGEdgeTop, 0)...
    Node& floating()                  { YGNodeStyleSetPositionType(yg, YGPositionTypeAbsolute); return *this; }
    Node& pin(YGEdge e, float v)      { YGNodeStyleSetPosition(yg, e, v); return *this; }
    Node& relative(float dx, float dy) {
        YGNodeStyleSetPosition(yg, YGEdgeLeft, dx);
        YGNodeStyleSetPosition(yg, YGEdgeTop, dy);
        return *this;
    }
    Node& add(Node& child);
    Node& onPaint(Paint p)            { paint = std::move(p); return *this; }
    Node& onPaintAfter(Paint p)       { paintAfter = std::move(p); return *this; }
    Node& hit(std::string id)         { hitId = std::move(id); return *this; }
    Node& clip()                      { clipChildren = true; return *this; }
    // Drawing only (the layout is unchanged): opacity, zoom about the centre, shift.
    Node& fade(float a)               { alpha = a; return *this; }
    Node& zoom(float s)               { zoomBy = s; return *this; }
    Node& shift(float dx, float dy)   { shiftX = dx; shiftY = dy; return *this; }
    // Not clickable (a dialog fading away): no hits in this subtree.
    Node& inert(bool on = true)       { noHits = on; return *this; }
    // Animate this node by identity (lists): `k` names it among the keyed nodes under the
    // same keyed ancestor. Only additions and removals move: a node that appears while that
    // ancestor was already shown slides in (Appear), one that goes slides out (Leave: it is
    // drawn as it last was, so its paint functions must not reach into data that went with
    // it), and its keyed siblings slide to make room or close the gap (Move). Re-sorting,
    // scrolling and resizing are not animated. how = 0: only names the anchor of its children.
    enum { Appear = 1, Move = 2, Leave = 4 };
    Node& key(std::string k, int how = Appear | Move | Leave) { animKey = std::move(k); animHow = how; return *this; }

    YGNodeRef yg = nullptr;
    std::vector<Node*> kids;
    Paint paint, paintAfter;
    std::string hitId;
    bool clipChildren = false;
    Rect frame;                       // absolute, filled by Layout::compute
    float alpha = 1, zoomBy = 1, shiftX = 0, shiftY = 0;
    bool noHits = false;
    std::string animKey;
    int animHow = 0;
    float animAlpha = 1, animDx = 0, animDy = 0;   // from Layout's animations
    bool isAnchor = false;            // keyed (or the root): children are known under animFull
    std::string animFull;

    // label data
    bool isLabel = false;
    std::string label;
    text::Font font = text::Regular;
    float fontSize = 13;
    Color color;
    int alignText = 0;
    Layout* owner = nullptr;
};

class Layout {
public:
    explicit Layout(text::TextSystem& ts) : ts_(ts) {}
    ~Layout() { reset(); }

    Node& box();
    Node& label(std::string s, text::Font f, float size, Color c, int alignText = 0);
    Node& spacer() { return box().grow(1); }

    void compute(Node& root, float availW, float availH, float originX = 0, float originY = 0);
    void paint(gfx::Renderer& r, Node& root, std::vector<Hit>* hits = nullptr);
    void reset();
    text::TextSystem& text() { return ts_; }
    // A keyed node is still fading or gliding: the window needs another frame.
    bool animating() const { return animating_; }

private:
    void place(Node& n, float px, float py);
    void paintNode(gfx::Renderer& r, Node& n, std::vector<Hit>* hits);
    void track(Node& n, const std::string& anchor, const Rect& anchorFrame, bool anchorWasShown);
    void animateKeyed(float availW, float availH);
    text::TextSystem& ts_;
    std::deque<Node> nodes_, prev_;   // last frame's nodes live on a frame (what left is copied)
    std::vector<Rect> hitClip_;
    int inert_ = 0;

    struct Track {
        std::string anchor;
        float rx = 0, ry = 0;          // place under its keyed ancestor
        uint64_t seen = 0;             // frame it was last laid out
        double appear0 = -1;           // when it started fading in
        double move0 = -1;             // when its glide started
        float fromX = 0, fromY = 0;    // the glide's starting offset
        Node* node = nullptr;          // this frame's node
        int how = 0;
    };
    // a node that left, sliding out where it was (a copy of its last frame)
    struct Ghost {
        std::deque<Node> nodes;
        std::string anchor;
        float rx = 0, ry = 0;          // where it was under its anchor
        double t0 = 0;
    };
    std::vector<Ghost> ghosts_;
    void paintGhosts(gfx::Renderer& r, Node& anchor);
    struct Moved { Node* n; Track* t; float dx, dy; };
    std::unordered_map<std::string, Track> tracks_;
    std::vector<Moved> moved_;
    std::unordered_map<std::string, int> born_;   // per anchor: keyed nodes new this frame
    uint64_t frame_ = 0;
    float lastW_ = -1, lastH_ = -1;
    bool animating_ = false;
};

} // namespace ui
