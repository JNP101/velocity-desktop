// Disk Utility: doing things (erase, partition, mount, check, LVM and ZFS, ...)
#include "diskutil.h"

namespace diskutil {

// ======================================================================= doing things

void DiskUtility::runSimple(const std::string& key, std::function<void(dk::Done)> fn, const std::string& failTitle) {
    busy_ = key;
    redraw();
    fn([this, failTitle](bool ok, const std::string& err) {
        busy_.clear();
        dk::refresh();
        rebuildItems();
        if (!ok) alert(failTitle, err);
        redraw();
    });
}

void DiskUtility::doMount() {
    Target t = target();
    if (!canMount(t)) return;
    if (t.kind == K::Volume && t.vol->fs == "crypto_LUKS") {
        if (t.vol->clearId.empty()) doUnlock();
        else runSimple(sel_, [id = t.vol->id](dk::Done d) { dk::lock(id, d); }, tr("The volume couldn't be locked."));
        return;
    }
    bool on = isMounted(t);
    switch (t.kind) {
    case K::Volume: {
        std::string id = t.vol->id;
        if (on) runSimple(sel_, [id](dk::Done d) { dk::unmount(id, d); }, tr("The volume couldn't be unmounted."));
        else runSimple(sel_, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        break;
    }
    case K::LV: {
        std::string id = t.lv->blockId;
        if (on) runSimple(sel_, [id](dk::Done d) { dk::unmount(id, d); }, tr("The volume couldn't be unmounted."));
        else runSimple(sel_, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        break;
    }
    case K::Pool:
    case K::Dataset: {
        std::string n = t.ds->name;
        runSimple(sel_, [n, on](dk::Done d) { dk::mountDataset(n, !on, d); },
                  tr("The dataset couldn't be mounted or unmounted."));
        break;
    }
    case K::Disk: {   // unmount all its volumes
        std::vector<std::string> ids;
        for (auto& v : t.disk->vols)
            if (v.mounted() && !v.system) ids.push_back(v.id);
        auto step = std::make_shared<std::function<void(size_t, dk::Done)>>();
        *step = [ids, step](size_t i, dk::Done d) {
            if (i >= ids.size()) return d(true, "");
            dk::unmount(ids[i], [i, d, step](bool ok, const std::string& e) {
                if (!ok) return d(false, e);
                (*step)(i + 1, d);
            });
        };
        runSimple(sel_, [step](dk::Done d) { (*step)(0, d); }, tr("The volumes couldn't be unmounted."));
        break;
    }
    default: break;
    }
}

void DiskUtility::doEject() {
    Target t = target();
    if (!canEject(t)) return;
    std::string id = t.disk->id;
    bool power = t.disk->canPowerOff && !t.disk->ejectable;
    runSimple("d:" + id, [id, power](dk::Done d) { power ? dk::powerOff(id, d) : dk::eject(id, d); },
              tr("The disk couldn't be ejected."));
}

void DiskUtility::doUnlock() {
    Target t = target();
    if (t.kind != K::Volume || t.vol->fs != "crypto_LUKS") return;
    askUnlock(t.vol->id, t.vol->name(), "");
}

// the passphrase for an encrypted volume (error: the last one's, asked again)
void DiskUtility::askUnlock(const std::string& id, const std::string& name, const std::string& error) {
    TextQuestion q;
    q.title = trf("Unlock “%1”", name);
    q.message = tr("Enter the passphrase to unlock this encrypted volume.");
    q.placeholder = tr("Passphrase");
    q.ok = tr("Unlock");
    q.secure = true;
    q.error = error;
    q.check = [](const std::string& p) { return p.empty() ? std::string(" ") : std::string(); };
    q.done = [this, id, name](const std::string& pass) {
        showProgress(trf("Unlocking “%1”…", name));
        dk::unlock(id, pass, [this, id, name](bool ok, const std::string& err) {
            closeProgress();
            if (!ok) {
                askUnlock(id, name, err.empty() ? tr("The passphrase is wrong.") : err);
                return;
            }
            dk::refresh();
            // and mount what is inside
            runSimple("v:" + id, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        });
    };
    askText(std::move(q));
}

void DiskUtility::doRename() {
    Target t = target();
    std::string id, cur;
    if (t.kind == K::Volume) id = t.vol->id, cur = t.vol->clearId.empty() ? t.vol->label : t.vol->clearLabel;
    else if (t.kind == K::LV) id = t.lv->blockId, cur = t.lv->label;
    else return;
    TextQuestion q;
    q.title = tr("Rename Volume");
    q.message = tr("The name shows in Files and in this list.");
    q.placeholder = tr("Name");
    q.initial = cur;
    q.ok = tr("Rename");
    q.check = [cur](const std::string& n) { return n == cur ? std::string(" ") : std::string(); };
    q.done = [this, id](const std::string& name) {
        showProgress(tr("Renaming the volume…"));
        dk::setLabel(id, name, [this](bool ok, const std::string& err) {
            closeProgress();
            dk::refresh();
            rebuildItems();
            if (!ok) alert(tr("The volume couldn't be renamed."), err);
            redraw();
        });
    };
    askText(std::move(q));
}

void DiskUtility::doErase() {
    Target t = target();
    if (!canErase(t)) return;
    auto fm = formats();
    if (fm.empty()) return alert(tr("Nothing can be made here."), tr("No filesystem tools are installed (mkfs.*)."));
    bool whole = t.kind == K::Disk;
    std::string name = titleOf(t);
    Sheet s;
    s.title = trf("Erase “%1”?", name);
    s.message = whole ? tr("Erasing this disk deletes all its volumes and all the data on them, and can't be undone. Choose a name, format and scheme.")
                      : tr("Erasing this volume deletes all the data on it, and can't be undone. Choose a name and format.");
    Field nm;
    nm.label = tr("Name");
    std::string def = whole ? tr("Untitled")
        : (t.kind == K::Volume && !t.vol->label.empty() ? t.vol->label : tr("Untitled"));
    nm.text.set(def, 0, def.size());
    s.fields.push_back(nm);
    Field f;
    f.kind = Field::Choice;
    f.label = tr("Format");
    f.options = formatNames(fm);
    if (whole && t.disk->external())   // a stick: one that every computer reads
        for (size_t i = 0; i < fm.size(); i++)
            if (std::string(fm[i].fs) == "exfat") f.sel = (int)i;
    s.fields.push_back(f);
    Field sc;
    sc.kind = Field::Choice;
    sc.label = tr("Scheme");
    sc.options = {tr("GUID Partition Map"), tr("Master Boot Record")};
    sc.sel = whole && t.disk->table == "dos" ? 1 : 0;
    sc.hidden = !whole;
    s.fields.push_back(sc);
    Field p1;
    p1.kind = Field::Secret;
    p1.label = tr("Passphrase");
    s.fields.push_back(p1);
    Field p2 = p1;
    p2.label = tr("Verify");
    s.fields.push_back(p2);
    s.ok = tr("Erase");
    s.risky = true;
    s.changed = [fm](Sheet& s) {
        bool enc = fm[s.fields[1].sel].encrypt;
        s.fields[3].hidden = s.fields[4].hidden = !enc;
        s.fields[0].hidden = std::string(fm[s.fields[1].sel].fs) == "swap";
    };
    s.validate = [fm](Sheet& s) -> std::string {
        const Fmt& f = fm[s.fields[1].sel];
        if (f.encrypt) {
            if (s.fields[3].text.text.size() < 4) return tr("Choose a passphrase of at least 4 characters.");
            if (s.fields[3].text.text != s.fields[4].text.text) return tr("The passphrases don't match.");
        }
        if (std::string(f.fs) == "vfat" && s.fields[0].text.text.size() > 11)
            return tr("An MS-DOS (FAT) name has at most 11 characters.");
        return "";
    };
    std::string id = whole ? t.disk->id : t.kind == K::LV ? t.lv->blockId : t.vol->id;
    std::string key = sel_;
    s.done = [this, fm, id, whole, key, name](Sheet& s) {
        const Fmt& f = fm[s.fields[1].sel];
        std::string label = s.fields[0].text.text, pass = s.fields[3].text.text;
        std::string scheme = s.fields[2].sel == 1 ? "dos" : "gpt";
        s.fields[3].text.clear();
        s.fields[4].text.clear();
        s.busy = true;
        s.status = trf("Erasing “%1”…", name);
        if (whole) s.steps = {{1, tr("Unmounting its volumes")}, {0, trf("Writing a new %1", tableName(scheme))},
                              {0, trf("Creating “%1” (%2)", label, tr(f.name))}};
        else s.steps = {{1, tr("Unmounting")}, {0, trf("Formatting as %1", tr(f.name))}};
        // the steps tick along as the time passes (UDisks2 does them in one call)
        auto adv = [this](size_t k) {
            return [this, k] {
                if (!sheet_.busy || k >= sheet_.steps.size()) return;
                for (size_t j = 0; j < k; j++) sheet_.steps[j].first = 2;
                sheet_.steps[k].first = 1;
                redraw();
            };
        };
        struct Later { std::function<void()> f; };
        for (size_t k = 1; k < s.steps.size(); k++)
            g_timeout_add(400 * k, [](gpointer p) -> gboolean {
                auto* l = static_cast<Later*>(p);
                l->f();
                delete l;
                return G_SOURCE_REMOVE;
            }, new Later{adv(k)});
        busy_ = key;
        auto done = [this](bool ok, const std::string& err) {
            busy_.clear();
            for (auto& st : sheet_.steps) st.first = ok ? 2 : st.first == 1 ? 3 : st.first;
            finish(sheet_, ok, err, tr("Erase process is complete."));
        };
        if (whole) dk::eraseDisk(id, scheme, f.fs, label, f.encrypt, pass, done);
        else dk::format(id, f.fs, label, f.encrypt, pass, done);
    };
    openSheet(std::move(s));
}

void DiskUtility::doFirstAid() {
    Target t = target();
    if (!canFirstAid(t)) return;
    if (t.kind == K::Pool || t.kind == K::Dataset) return doScrub();
    std::vector<std::pair<std::string, std::string>> vols;   // id, name
    if (t.kind == K::Disk) {
        for (auto& v : t.disk->vols)
            if (dk::canCheck(v.clearId.empty() ? v.fs : v.clearFs) && !v.system) vols.push_back({v.id, v.name()});
    } else if (t.kind == K::Volume) {
        vols.push_back({t.vol->id, t.vol->name()});
    } else if (t.kind == K::LV) {
        vols.push_back({t.lv->blockId, t.lv->name});
    }
    if (vols.empty()) return;
    Sheet s;
    s.title = trf("Run First Aid on “%1”?", titleOf(t));
    s.message = tr("First Aid checks the volume for errors, and repairs it if needed. Mounted volumes are unmounted while they are checked, then mounted again.");
    s.ok = tr("Run");
    std::string key = sel_;
    s.done = [this, vols, key](Sheet& s) {
        s.busy = true;
        s.status = tr("Running First Aid…");
        s.steps.clear();
        for (auto& v : vols) s.steps.push_back({0, trf("Checking “%1”", v.second)});
        busy_ = key;
        auto bad = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
        auto step = std::make_shared<std::function<void(size_t)>>();
        *step = [this, vols, bad, step](size_t i) {
            if (i >= vols.size()) {
                busy_.clear();
                if (bad->empty()) return finish(sheet_, true, "", tr("First Aid found no problems."));
                finish(sheet_, true, "", trf("First Aid found problems on %1 volumes.", std::to_string(bad->size())));
                sheet_.status = bad->size() == 1 ? trf("“%1” needs repair.", (*bad)[0].second)
                                                 : trf("%1 volumes need repair.", std::to_string(bad->size()));
                sheet_.failed = true;
                sheet_.again = tr("Repair");
                sheet_.againDone = [this, bad](Sheet& s) {
                    s.finished = s.failed = false;
                    s.again.clear();
                    s.busy = true;
                    s.status = tr("Repairing…");
                    s.steps.clear();
                    for (auto& v : *bad) s.steps.push_back({0, trf("Repairing “%1”", v.second)});
                    auto rep = std::make_shared<std::function<void(size_t)>>();
                    *rep = [this, bad, rep](size_t i) {
                        if (i >= bad->size()) return finish(sheet_, true, "", tr("First Aid process is complete."));
                        sheet_.steps[i].first = 1;
                        redraw();
                        dk::repair((*bad)[i].first, [this, i, rep](bool ok, const std::string& err) {
                            if (!ok) {
                                sheet_.steps[i].first = 3;
                                return finish(sheet_, false, err, "");
                            }
                            sheet_.steps[i].first = 2;
                            (*rep)(i + 1);
                        });
                    };
                    (*rep)(0);
                };
                return;
            }
            sheet_.steps[i].first = 1;
            redraw();
            dk::check(vols[i].first, [this, i, vols, bad, step](bool ok, bool clean, const std::string& err) {
                if (!ok) {
                    sheet_.steps[i].first = 3;
                    busy_.clear();
                    return finish(sheet_, false, err, "");
                }
                sheet_.steps[i].first = 2;
                if (!clean) {
                    sheet_.steps[i].second = trf("“%1” has errors", vols[i].second);
                    sheet_.steps[i].first = 3;
                    bad->push_back(vols[i]);
                }
                (*step)(i + 1);
            });
        };
        (*step)(0);
    };
    openSheet(std::move(s));
}

void DiskUtility::doAdd() {
    Target t = target();
    if (!canAdd(t)) return;
    if (t.kind == K::Disk || t.kind == K::Volume) {
        doPartition();
        // add one at once in the free space (or by splitting the selected volume)
        if (ped_.open) pedAdd();
        return;
    }
    if (t.kind == K::VG || t.kind == K::LV) {
        const dk::VG& g = *t.vg;
        auto fm = formats();
        Sheet s;
        s.title = trf("Add a logical volume to “%1”", g.name);
        s.message = trf("%1 free in the volume group.", sizeStr(g.free));
        Field n;
        n.label = tr("Name");
        std::string def = "lv" + std::to_string(g.lvs.size() + 1);
        n.text.set(def, 0, def.size());
        s.fields.push_back(n);
        Field z;
        z.label = tr("Size");
        std::string sz = gbField(g.free);
        z.text.set(sz, 0, sz.size());
        s.fields.push_back(z);
        Field f;
        f.kind = Field::Choice;
        f.label = tr("Format");
        f.options = formatNames(fm);
        f.options.push_back(tr("None"));
        // no encrypted choice here: the LV is formatted after it is made
        s.fields.push_back(f);
        s.ok = tr("Create");
        u64 free = g.free;
        s.validate = [free](Sheet& s) -> std::string {
            const std::string& n = s.fields[0].text.text;
            if (n.empty() || n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != std::string::npos ||
                n[0] == '-')
                return tr("A logical volume's name uses letters, digits and . _ + - only.");
            u64 z = parseSize(s.fields[1].text.text, 1000000000ull);
            if (!z) return tr("Enter a size, like 20 GB.");
            if (z > free + free / 100) return trf("There is only %1 free.", sizeStr(free));
            return "";
        };
        std::string vg = g.id;
        s.done = [this, vg, fm, free](Sheet& s) {
            std::string name = s.fields[0].text.text;
            u64 z = std::min(parseSize(s.fields[1].text.text, 1000000000ull), free);
            int fi = s.fields[2].sel;
            std::string fs = fi < (int)fm.size() ? fm[fi].fs : "";
            s.busy = true;
            s.status = tr("Creating the logical volume…");
            s.steps = {{1, trf("Creating “%1” (%2)", name, sizeStr(z))}};
            if (!fs.empty()) s.steps.push_back({0, trf("Formatting as %1", fsName(fs))});
            dk::createLV(vg, name, z, fs, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The logical volume is ready."));
            });
        };
        openSheet(std::move(s));
        return;
    }
    if (t.kind == K::Pool || t.kind == K::Dataset) {
        std::string parent = t.ds->name;
        Sheet s;
        s.title = trf("Add a dataset to “%1”", parent);
        s.message = tr("A dataset is a filesystem in the pool, with its own settings and snapshots. It is mounted under its parent.");
        Field n;
        n.label = tr("Name");
        std::string def = tr("untitled");
        n.text.set(def, 0, def.size());
        s.fields.push_back(n);
        s.ok = tr("Create");
        s.validate = [](Sheet& s) -> std::string {
            const std::string& n = s.fields[0].text.text;
            if (n.empty() || n.find_first_of("/@ ") != std::string::npos)
                return tr("The name can't be empty or have / @ or spaces in it.");
            return "";
        };
        s.done = [this, parent](Sheet& s) {
            std::string full = parent + "/" + s.fields[0].text.text;
            s.busy = true;
            s.steps = {{1, trf("Creating “%1”", full)}};
            dk::createDataset(full, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The dataset is ready."));
            });
        };
        openSheet(std::move(s));
    }
}

void DiskUtility::doDelete() {
    Target t = target();
    if (!canDelete(t)) return;
    Sheet s;
    s.risky = true;
    s.ok = tr("Delete");
    std::string name = titleOf(t);
    switch (t.kind) {
    case K::Volume: {
        s.title = trf("Delete the partition “%1”?", name);
        s.message = tr("Everything on it will be lost. Its space becomes free space on the disk.");
        std::string id = t.vol->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deletePartition(id, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The partition was deleted."));
            });
        };
        break;
    }
    case K::LV: {
        s.title = trf("Delete the logical volume “%1”?", name);
        s.message = tr("Everything on it will be lost. Its space goes back to the volume group.");
        std::string id = t.lv->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deleteLV(id, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The logical volume was deleted."));
            });
        };
        break;
    }
    case K::VG: {
        s.title = trf("Delete the volume group “%1”?", name);
        s.message = trf("Its %1 logical volumes and everything on them will be lost, and its partitions freed.",
                        std::to_string(t.vg->lvs.size()));
        std::string id = t.vg->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deleteVG(id, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The volume group was deleted."));
            });
        };
        break;
    }
    case K::Dataset: {
        std::string full = t.ds->name;
        s.title = trf("Destroy the dataset “%1”?", full);
        s.message = tr("It, the datasets in it and all their snapshots will be destroyed. This can't be undone.");
        s.ok = tr("Destroy");
        s.done = [this, full](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Destroying “%1”", full)}};
            dk::destroyDataset(full, [this](bool ok, const std::string& err) {
                finish(sheet_, ok, err, tr("The dataset was destroyed."));
            });
        };
        break;
    }
    default: return;
    }
    openSheet(std::move(s));
}

void DiskUtility::doResizeLV() {
    Target t = target();
    if (t.kind != K::LV) return;
    const dk::LV& l = *t.lv;
    Sheet s;
    s.title = trf("Resize “%1”", l.name);
    s.message = trf("Now %1; up to %2 (what is free in the volume group). Its filesystem is resized with it.",
                    sizeStr(l.size),
                    sizeStr(l.size + t.vg->free));
    Field z;
    z.label = tr("New Size");
    std::string sz = gbField(l.size);
    z.text.set(sz, 0, sz.size());
    s.fields.push_back(z);
    s.ok = tr("Resize");
    u64 max = l.size + t.vg->free, used = l.hasUsage ? l.used : 0;
    s.validate = [max, used](Sheet& s) -> std::string {
        u64 z = parseSize(s.fields[0].text.text, 1000000000ull);
        if (!z) return tr("Enter a size, like 20 GB.");
        if (z > max + max / 200) return trf("At most %1.", sizeStr(max));
        if (z < used) return trf("At least %1: that much is used.", sizeStr(used));
        return "";
    };
    std::string id = l.id;
    s.done = [this, id, max](Sheet& s) {
        u64 z = std::min(parseSize(s.fields[0].text.text, 1000000000ull), max);
        s.busy = true;
        s.steps = {{1, trf("Resizing to %1", sizeStr(z))}};
        dk::resizeLV(id, z, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("Resized.")); });
    };
    openSheet(std::move(s));
}

void DiskUtility::doActivate() {
    Target t = target();
    if (t.kind != K::LV) return;
    std::string id = t.lv->id;
    bool on = !t.lv->active;
    runSimple(sel_, [id, on](dk::Done d) { dk::activateLV(id, on, d); }, tr("The logical volume couldn't be changed."));
}

void DiskUtility::doSnapshot() {
    Target t = target();
    if (t.kind != K::Dataset && t.kind != K::Pool) return;
    if (!t.ds) return;
    std::string n = t.ds->name;
    Sheet s;
    s.title = trf("Take a snapshot of “%1”", n);
    s.message = tr("A snapshot keeps the dataset as it is now; it takes no space until the files change.");
    Field f;
    f.label = tr("Name");
    time_t now_ = time(nullptr);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d-%H%M", localtime(&now_));
    f.text.set(buf, 0, strlen(buf));
    s.fields.push_back(f);
    s.ok = tr("Take Snapshot");
    s.validate = [](Sheet& s) -> std::string {
        const std::string& n = s.fields[0].text.text;
        return n.empty() || n.find_first_of("/@ ") != std::string::npos
            ? tr("The name can't be empty or have / @ or spaces in it.") : "";
    };
    s.done = [this, n](Sheet& s) {
        std::string snap = s.fields[0].text.text;
        s.busy = true;
        s.steps = {{1, n + "@" + snap}};
        dk::snapshotDataset(n, snap, [this](bool ok, const std::string& err) {
            finish(sheet_, ok, err, tr("The snapshot was taken."));
        });
    };
    openSheet(std::move(s));
}

void DiskUtility::doScrub() {
    Target t = target();
    if (!t.pool) return;
    std::string p = t.pool->name;
    Sheet s;
    s.title = trf("Scrub the pool “%1”?", p);
    s.message = tr("A scrub reads every block in the pool and repairs what doesn't match its checksum from the other copies. It runs in the background; the pool stays usable.");
    s.ok = tr("Scrub");
    s.done = [this, p](Sheet& s) {
        s.busy = true;
        s.steps = {{1, trf("Starting a scrub of “%1”", p)}};
        dk::scrubPool(p, [this](bool ok, const std::string& err) {
            finish(sheet_, ok, err, tr("The scrub is running."));
        });
    };
    openSheet(std::move(s));
}

void DiskUtility::doNewVG() {
    const auto& st = dk::state();
    if (!st.lvmModule && !dk::fake())
        return alert(tr("LVM isn't available."), tr("Install udisks2-lvm2 (and lvm2) to make volume groups."));
    // what can go in one: partitions not in use by anything
    std::vector<std::pair<std::string, std::string>> cands;
    Target t = target();
    for (auto& d : st.disks)
        for (auto& v : d.vols)
            if (v.kind == dk::VKind::Partition && !v.system && !v.mounted() && !v.swapOn && v.fs != "LVM2_member" &&
                v.fs != "zfs_member" && v.clearId.empty())
                cands.push_back({v.id,
                                 v.device.substr(v.device.rfind('/') + 1) + " — " +
                                 (v.name().empty() ? tr("Untitled") : v.name()) +
                                           " (" + sizeStr(v.size) + ", " + fsName(v.fs, v.fsVersion) + ")"});
    if (cands.empty())
        return alert(tr("No partition is free for a volume group."),
                     tr("Make a partition first (Partition…), or unmount one."));
    Sheet s;
    s.title = tr("New Volume Group");
    s.message = tr("The partitions you choose become LVM physical volumes: what is on them now is erased.");
    Field n;
    n.label = tr("Name");
    std::string def = "vg" + std::to_string(st.vgs.size());
    n.text.set(def, 0, def.size());
    s.fields.push_back(n);
    for (auto& [id, label] : cands) {
        Field c;
        c.kind = Field::Check;
        c.label = label;
        c.on = t.kind == K::Volume && t.vol->id == id;
        s.fields.push_back(c);
    }
    s.ok = tr("Create");
    s.risky = true;
    s.validate = [](Sheet& s) -> std::string {
        const std::string& n = s.fields[0].text.text;
        if (n.empty() || n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != std::string::npos)
            return tr("A volume group's name uses letters, digits and . _ + - only.");
        for (size_t i = 1; i < s.fields.size(); i++)
            if (s.fields[i].on) return "";
        return tr("Choose at least one partition.");
    };
    s.done = [this, cands](Sheet& s) {
        std::vector<std::string> ids;
        for (size_t i = 1; i < s.fields.size(); i++)
            if (s.fields[i].on) ids.push_back(cands[i - 1].first);
        std::string name = s.fields[0].text.text;
        s.busy = true;
        s.steps = {{1, trf("Creating “%1” on %2 partitions", name, std::to_string(ids.size()))}};
        dk::createVG(name, ids, [this](bool ok, const std::string& err) {
            finish(sheet_, ok, err, tr("The volume group is ready."));
        });
    };
    openSheet(std::move(s));
}

void DiskUtility::doInfo() {
    if (target().kind == K::Header) return;
    infoOpen_ = true;
    redraw();
}

} // namespace diskutil
