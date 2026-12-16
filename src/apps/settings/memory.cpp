// System Settings ▸ General ▸ Memory Compression: ZRAM (zram.h) - whether there is compressed memory, how
// big it may grow, how it compresses and how eagerly the kernel uses it (swappiness); what it holds now,
// and the swap on disks beside it.
#include "settings.h"
#include "zram.h"

#include <cmath>

namespace settings {

namespace {

std::string ratio(uint64_t a, uint64_t b) {
    if (!b) return "";
    char s[16];
    snprintf(s, sizeof s, "%.1f:1", (double)a / b);
    return s;
}

// each algorithm in a few words: what it is good at
std::string algorithmName(const std::string& a) {
    if (a == "zstd") return trf("%1 (best compression)", "zstd");
    if (a == "lz4") return trf("%1 (fastest)", "lz4");
    if (a == "lzo-rle") return trf("%1 (balanced)", "lzo-rle");
    return a;
}

} // namespace

Page SystemSettings::memoryCompression() {
    const zram::State st = zram::read();
    Page p;
    p.heroTitle = tr("Memory Compression");
    p.heroText = tr("Memory apps aren't using is kept compressed in RAM (ZRAM) rather than on the disk, so more "
                    "apps fit before the computer slows down.");
    p.heroIcon = "square.stack.3d.up";
    p.heroTile = cPurple;
    const bool idle = zram::busy().empty();
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(zram::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    auto done = [this](bool ok, const std::string& err) {
        if (!ok) alert(tr("The change couldn't be made."), tr(err.c_str()));
        redraw();
    };
    // a change: everything as it is, with one thing different
    auto apply = [this, done](bool on, int percent, std::string algorithm, int swappiness) {
        zram::set(on, percent, algorithm, swappiness, done);
        redraw();
    };

    if (!st.generator) {
        Group g{tr("Memory Compression")};
        g.rows.push_back(withDetail(value(tr("zram-generator isn't installed"), ""),
                                    tr("Memory compression is set up at startup by zram-generator.")));
        if (!st.installer.empty()) {
            Row b = button("zram-generator", tr("Install…"), [this, done] {
                zram::install(done);
                redraw();
            });
            b.enabled = idle;
            g.rows.push_back(b);
        }
        p.groups.push_back(g);
    }

    const int pct = st.percent > 0 ? st.percent : 50;
    const int swOurs = st.swappinessOurs ? st.swappiness : -1;
    Group g{st.generator ? tr("Memory Compression") : "",
            st.generator ? tr("Changes apply now, with an administrator's password") : ""};
    if (st.generator) {
        Row on = toggle(tr("Compress Memory"), st.configured, [apply, st, pct, swOurs](bool v) {
            // on: the swappiness that suits compressed memory, unless one was chosen; off: the kernel's again
            apply(v, pct, st.algorithm, !v ? -1 : swOurs < 0 ? 180 : swOurs);
        });
        on.enabled = idle;
        on.detail = st.active ? trf("Using up to %1", bytes(st.disksize)) : st.configured ? tr("From the next start")
                              : "";
        g.rows.push_back(on);

        // its size: a share of the memory
        static const int sizes[] = {25, 50, 75, 100, 150, 200};
        std::vector<std::string> opts;
        int sel = -1;
        for (int i = 0; i < 6; i++) {
            opts.push_back(trf("%1% of memory (%2)", sizes[i], bytes(st.memory / 100 * sizes[i])));
            if (sizes[i] == st.percent) sel = i;
        }
        if (sel < 0) {   // someone else's expression: shown as it is, until a size is chosen
            opts.push_back(st.sizeExpr);
            sel = 6;
        }
        Row size = popup(tr("Size"), opts, sel, [apply, st, swOurs](int i) {
            static const int sizes[] = {25, 50, 75, 100, 150, 200};
            if (i < 6) apply(true, sizes[i], st.algorithm, swOurs);
        });
        size.enabled = idle && st.configured;
        size.detail = tr("The most it holds, before compression");
        g.rows.push_back(size);

        std::vector<std::string> algs;
        int asel = 0;
        for (size_t i = 0; i < st.algorithms.size(); i++) {
            algs.push_back(algorithmName(st.algorithms[i]));
            if (st.algorithms[i] == st.algorithm) asel = (int)i;
        }
        Row alg = popup(tr("Compression"), algs, asel, [apply, st, pct, swOurs](int i) {
            if (i >= 0 && i < (int)st.algorithms.size()) apply(true, pct, st.algorithms[i], swOurs);
        });
        alg.enabled = idle && st.configured;
        g.rows.push_back(alg);

        // swappiness: how soon the kernel moves memory there rather than dropping files it has cached
        static const int sws[] = {-1, 100, 150, 180};
        std::vector<std::string> sopts = {trf("System Default (%1)", 60), "100", "150",
                                          trf("%1 (recommended)", 180)};
        int ssel = 0;
        for (int i = 1; i < 4; i++)
            if (swOurs == sws[i]) ssel = i;
        if (swOurs >= 0 && ssel == 0) {
            sopts.push_back(std::to_string(swOurs));
            ssel = 4;
        }
        Row swp = popup(tr("Swappiness"), sopts, ssel, [apply, st, pct](int i) {
            static const int sws[] = {-1, 100, 150, 180};
            if (i < 4) apply(st.configured, pct, st.algorithm, sws[i]);
        });
        swp.enabled = idle;
        swp.detail = trf("How soon memory is compressed: now %1", st.swappiness);
        g.rows.push_back(swp);
        p.groups.push_back(g);
    }

    // what it holds now
    if (st.active) {
        Group now{tr("Now"), "/dev/zram0"};
        now.rows.push_back(value(tr("Holding"), bytes(st.stored)));
        if (st.stored) {
            now.rows.push_back(value(tr("Compressed To"), bytes(st.compressed) + " (" +
                                                          ratio(st.stored, st.compressed) + ")"));
            now.rows.push_back(value(tr("Memory Used"), bytes(st.used)));
            if (st.stored > st.used) now.rows.push_back(value(tr("Memory Saved"), bytes(st.stored - st.used)));
        }
        now.rows.push_back(value(tr("Size"), bytes(st.disksize)));
        if (!st.algorithmNow.empty()) now.rows.push_back(value(tr("Compression"), st.algorithmNow));
        now.rows.push_back(value(tr("Priority"), std::to_string(st.priority)));
        p.groups.push_back(now);
    }

    // swap on the disks: used once compressed memory is full (it is first: a higher priority)
    Group disk{tr("Swap on Disk")};
    for (const auto& d : st.disks)
        disk.rows.push_back(withDetail(value(d.name, trf("%1 of %2 used", bytes(d.used), bytes(d.size))),
                                       trf("%1, priority %2", d.type == "file" ? tr("File") : tr("Partition"),
                                           d.priority)));
    if (disk.rows.empty()) disk.rows.push_back(value(tr("None"), ""));
    p.groups.push_back(disk);

    return p;
}

} // namespace settings
