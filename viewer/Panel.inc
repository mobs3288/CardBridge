// viewer fragment: panel, progress overlay, paint (included in order by main.cpp)

// The "i" information icon's panel rect for a part row drawn at vertical position `y`, or an empty
// rect when the part has no missing-mod info icon to show. Mirrors the icon drawn in DrawPanel so
// hover and click hit-testing use the exact same geometry.
RECT ModInfoIconRect(const assemble::ScenePart& p, int y) {
    if (p.status != "missing-mod" && p.status != "missing-list-entry" && p.status != "missing-bundle")
        return {};
    if (p.modGuid.empty() && p.modName.empty()) return {};
    return RECT{34, y + 3, 34 + 14, y + 3 + kRowH - 6};
}

// Builds the missing-mod information popup body for a scene part, reusing the data the resolver
// already collected (mod name, GUID, bundle/asset, which outfit/component requires it).
std::string BuildMissingModInfo(const assemble::ScenePart& p, const card::Card& card, int outfit) {
    std::string out;
    out += "The part \"" + p.id + "\" (" + p.label + ") requires a mod that is not installed.\n\n";
    if (!p.modName.empty()) out += "Mod: " + p.modName + "\n";
    if (!p.modGuid.empty()) out += "GUID: " + p.modGuid + "\n";
    if (!p.modVersion.empty()) out += "Version: " + p.modVersion + "\n";
    if (!p.modAuthor.empty()) out += "Author: " + p.modAuthor + "\n";
    if (!p.detail.empty()) out += "Reason: " + p.detail + "\n";
    out += "Status: " + p.status + "\n";
    if (!p.bundle.empty()) out += "Bundle: " + p.bundle + "\n";
    if (outfit >= 0) out += "Required by: outfit " + std::to_string(outfit + 1) + ", component \"" + p.property + "\"\n";
    else out += "Required by: component \"" + p.property + "\"\n";
    out += "\nInstall the mod (or remove the part that needs it) to make this part render again.";
    return out;
}

void ShowMissingModInfo(const assemble::ScenePart& p, const card::Card& card, int outfit) {
    g.modInfoDialogText = BuildMissingModInfo(p, card, outfit);
    g.modInfoDialogOpen = true;
    if (std::getenv("CARDBRIDGE_DEBUG_MISSING")) std::fprintf(stderr, "missing-mod info: %s\n", g.modInfoDialogText.c_str());
    HWND owner = g.hwnd;
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = owner;
    cfg.pszWindowTitle = L"CardBridge - Missing mod";
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    cfg.dwCommonButtons = TDCBF_OK_BUTTON | TDCBF_CANCEL_BUTTON;
    cfg.pszMainInstruction = L"A required mod is not installed";
    std::wstring w = Utf8ToWide(g.modInfoDialogText);
    cfg.pszContent = w.c_str();
    cfg.nDefaultButton = IDOK;
    TaskDialogIndirect(&cfg, nullptr, nullptr, nullptr);
    g.modInfoDialogOpen = false;
}

void DrawPanel(ui::Surface& s, const RECT& clip) {
    std::shared_ptr<Loaded> L = Current();
    std::string modsInfo;
    { std::lock_guard<std::recursive_mutex> lk(g.mu); modsInfo = g.modsInfo; }
    const int H = s.height();
    const PanelLayout l = Lay(H);
    double lapT = NowMs();
    auto lap = [&](int i) { const double t = NowMs(); g.prof.sec[i] += t - lapT; lapT = t; };
    s.Begin(clip);
    s.Fill(clip, ui::kBg);
    lap(0);
    if (clip.top < kHeaderBottom) g.prof.sec[7] += 1.0;

    // header and toolbar ---------------------------------------------------------------------------------------------
    if (TouchesY(clip, 0, kHeaderBottom)) DrawHeader(s, clip, l, L, modsInfo);
    if (TouchesY(clip, l.open.top, l.open.bottom)) {
        Button(s, l.open, "Open", g.hoverButton == 1, false, true);   // secondary: the file picker, not the work
        const exporter::ExportFormat fmt = ViewerExportFormat();
        const std::string fmtLabel = exporter::FormatName(fmt);
        const bool wip = fmt != exporter::ExportFormat::Pmx;
        Button(s, l.exportPmx, g.exporting ? "Exporting..." : ("Export " + fmtLabel), g.hoverButton == 2, false, L != nullptr && !g.busy && !g.exporting, Btn::Primary);
        // Non-PMX targets are clearly marked as work in progress; PMX stays the plain, supported default.
        Button(s, l.exportFormat, wip ? ("WIP " + fmtLabel) : ("Fmt: " + fmtLabel),
               g.hoverButton == 61, false, !g.busy && !g.exporting, wip ? Btn::Wip : Btn::Normal);
        Button(s, l.issues, "Issues", g.hoverButton == 3, g.showIssues, L != nullptr);
        Button(s, l.reset, "Reset view", g.hoverButton == 4, false, L != nullptr);
        Button(s, l.all, "All", g.hoverButton == 5, false, L != nullptr);
        Button(s, l.asExported, "MMD", g.hoverButton == 6, g.showExp, L != nullptr);   // X: the exported PMX as MikuMikuDance shows it
    }
    // Loading bar: a thin strip in the gap under the toolbar (the only spare
    // space; nothing moves). The viewport overlay carries the labels.
    if (TouchesY(clip, l.open.bottom + 1, l.open.bottom + 11)) {
        const ProgSnapshot ps = GetProgSnapshot();
        if (ps.active) {
            const double phase = static_cast<double>(GetTickCount64() % 1200) / 1200.0;
            s.ProgressBar(RECT{10, l.open.bottom + 3, kPanel - 10, l.open.bottom + 9}, ps.frac, phase);
        }
    }

    lap(1);
    // outfit: the counter and the game's name for the coordinate, over a row of slots that can be clicked (Left / Right still step) ----
    if (TouchesY(clip, l.outfitNameTop - 4, l.outfitChipsTop + kOutfitChipH + 4)) {
        int shown = L ? L->outfit : -1;
        if (g.busy && g.loadingOutfit >= 0) shown = g.loadingOutfit;
        if (L && L->outfits > 0) shown = std::clamp(shown, 0, L->outfits - 1);
        // Does an imported outfit overwrite a slot right now? (drives the amber marks)
        bool clothC = false;
        int cOutfit = -1;
        if (L && L->card.hasClothing) { clothC = true; cOutfit = L->card.clothingOutfit; }
        else { std::lock_guard<std::recursive_mutex> lk(g.mu); clothC = !g.clothingPins.empty(); cOutfit = g.clothingPins.empty() ? -1 : g.clothingPins.back().dstOutfit; }
        s.Text(g.fontSemi, ui::kDim, 12, l.outfitNameTop + 2, "OUTFIT");
        if (L && L->outfits > 0) {
            // Hovering a slot previews that outfit's name without loading it.
            const int preview = g.hoverOutfit >= 0 && g.hoverOutfit < L->outfits ? g.hoverOutfit : shown;
            const COLORREF nameColor = g.busy ? ui::kAccent : g.hoverOutfit >= 0 ? ui::kAccentHi : ui::kText;
            const RECT nameClip{74, l.outfitNameTop, kPanel - 64, l.outfitNameTop + 20};
            s.Text(g.fontBold, nameColor, 74, l.outfitNameTop, ClipText(L->card.outfitName(preview), 30), &nameClip);
            char count[32];
            std::snprintf(count, sizeof count, "%d / %d", shown + 1, L->outfits);
            s.TextRight(g.fontBold, clothC ? ui::kAmber : ui::kSub, kPanel - 12, l.outfitNameTop, count);
        } else {
            s.Text(g.fontUi, ui::kDim, 74, l.outfitNameTop, g.busy ? "loading ..." : "no card");
        }
        const int chips = L ? std::min(L->outfits, OutfitChipsPerRow()) : 0;
        for (int i = 0; i < chips; ++i) {
            const bool marked = clothC && i == cOutfit;   // the slot whose base outfit was replaced
            Button(s, OutfitChipRect(l, i), marked ? (std::to_string(i + 1) + "*") : std::to_string(i + 1),
                   g.hoverOutfit == i, i == shown, L != nullptr && !g.busy);
        }
    }
    // outfit file: which slot holds the imported outfit (if any), the way back
    // to the card's own clothes for it, and the slot it can move between
    // without re-dropping the file. The buttons are drawn greyed when nothing
    // is imported, so the reset exists (and is findable) before the first drop.
    if (TouchesY(clip, l.outfitClothTop, l.outfitClothTop + 20)) {
        std::string clothingName;
        int clothingOutfit = -1;
        bool hasClothing = false;
        {
            std::lock_guard<std::recursive_mutex> lk(g.mu);
            hasClothing = !g.clothingPins.empty();
            clothingName = ClothingDisplayName();
            clothingOutfit = hasClothing ? g.clothingPins.back().dstOutfit : -1;
        }
        int shown = L ? L->outfit : -1;
        if (g.busy && g.loadingOutfit >= 0) shown = g.loadingOutfit;
        const bool onThisOutfit = hasClothing && clothingOutfit == shown;
        // The slot it overwrote is the base outfit it replaced ("*" on its chip).
        // Short label: the < > slot picker takes the rest of the row.
        const RECT clothClip{12, l.outfitClothTop, 144, l.outfitClothTop + 20};
        if (hasClothing) {
            const std::string where = "#" + std::to_string(clothingOutfit + 1) + " " + ClipText(clothingName, 14);
            s.Text(g.fontSmall, onThisOutfit ? ui::kAmber : ui::kDim, 12, l.outfitClothTop + 3,
                   ClipText("Added: " + where, 20), &clothClip);
        } else {
            s.Text(g.fontSmall, ui::kDim, 12, l.outfitClothTop + 3, ClipText("card's own clothing", 20), &clothClip);
        }
        const bool canPrev = hasClothing && L && clothingOutfit > 0;
        const bool canNext = hasClothing && L && clothingOutfit + 1 < L->outfits;
        Button(s, l.clothingPrev, "<", g.hoverButton == 8, false, canPrev && !g.busy);
        Button(s, l.clothingNext, ">", g.hoverButton == 9, false, canNext && !g.busy);
        Button(s, l.clothingExport, "Export clothes", g.hoverButton == 21, false, L != nullptr && !g.busy && !g.exporting);
        Button(s, l.clothingReset, "Reset", g.hoverButton == 7, false, L != nullptr && !g.busy && hasClothing);
    }

    lap(2);
    // tabs: two rows of five equal pills ----------------------------------------------------------------------------------
    if (TouchesY(clip, l.tabs[0].top - 2, l.tabs[TabCount - 1].bottom + 2)) {
        for (int i = 0; i < TabCount; ++i) {
            const RECT& t = l.tabs[i];
            const bool act = !g.showIssues && g.tab == i, hot = g.hoverButton == 10 + i;
            const bool usable = L != nullptr || i == TabSettings;
            s.FillRound(t, ui::kRad, act ? ui::kSelect : hot ? ui::kCardHi : ui::kCard);
            if (act) s.StrokeRound(t, ui::kRad, ui::kAccent);
            const char* label = (L && L->NativePmx() && i == TabParts) ? "Model" : kTabNames[i];
            s.TextCentered(g.fontSemi, !usable ? ui::kFaint : act ? ui::kAccentHi : hot ? ui::kText : ui::kSub, t, label);
        }
    }

    lap(3);
    // the list: parts, issues, sliders or bones ---------------------------------------------------------------------------
    const RECT listCard{6, l.partsTop - 4, kPanel - 6, l.partsBottom + 3};
    if (Touches(clip, listCard)) {
        s.FillRound(listCard, ui::kRadLg, ui::kCard);
        s.StrokeRound(listCard, ui::kRadLg, ui::kLine);
        const RECT listClip{6, l.partsTop, kPanel - 6, l.partsBottom};
        RECT sub;
        const bool inList = IntersectRect(&sub, &clip, &listClip) != 0;
        const RECT clipText{10, l.partsTop, kPanel - 14, l.partsBottom};
        if (!L && g.tab != TabSettings && g.tab != TabAssets) {
            s.Text(g.fontUi, g.busy ? ui::kAccent : ui::kDim, 14, l.partsTop + 4, g.busy ? "loading the card ..." : "no card loaded");
        } else if (g.showIssues) {
            // Issues, issue by issue: a coloured severity marker, the item's id in brackets, the reason,
            // wrapped to the panel width. More readable than one clipped log line per message.
            std::vector<std::pair<std::string, LogKind>> lines;
            const size_t wrapCol = 46;   // fontLog is monospaced ~7 px/char, the panel is 380 px wide
            auto emit = [&](const std::string& head, const LogKind k, const std::string& msg) {
                size_t pos = 0;
                size_t room = wrapCol > head.size() ? wrapCol - head.size() : 0;   // chars left on the first line
                if (msg.size() <= room) { lines.push_back({head + msg, k}); return; }
                size_t end = std::min(head.size() + room, msg.size());
                size_t cut = msg.rfind(' ', end);
                if (cut == std::string::npos || cut == 0) cut = end;
                else ++cut;
                lines.push_back({head + msg.substr(0, cut), k});
                pos = cut;
                while (pos < msg.size()) {
                    while (pos < msg.size() && msg[pos] == ' ') ++pos;
                    if (msg.size() - pos <= wrapCol) { lines.push_back({std::string("    ") + msg.substr(pos), k}); return; }
                    size_t e = std::min(pos + wrapCol, msg.size());
                    size_t c = msg.rfind(' ', e);
                    if (c == std::string::npos || c <= pos) c = e;
                    else ++c;
                    lines.push_back({std::string("    ") + msg.substr(pos, c - pos), k});
                    pos = c;
                }
            };
            for (const auto& i : L->scene.issues) {
                const LogKind k = i.severity == "error" ? LogKind::Error : LogKind::Warn;
                const std::string sev = i.severity == "error" ? "ERROR" : "WARN ";
                emit(sev + "  " + (i.part.empty() ? "(whole card)" : "[" + i.part + "]") + "  ", k, i.message);
            }
            const int visible = std::max(1, (l.partsBottom - l.partsTop) / 16);
            g.partScroll = std::max(0, std::min(g.partScroll, static_cast<int>(lines.size()) - visible));
            g.partPos = std::clamp(g.partPos, 0.0f, static_cast<float>(std::max(0, static_cast<int>(lines.size()) - visible)));
            if (inList) {
                s.Begin(sub);
                const ListView v = ViewOf(l.partsTop, l.partsBottom, g.partPos, 16);
                for (int i = 0; i < v.count; ++i) {
                    const int idx = v.first + i;
                    if (idx >= static_cast<int>(lines.size())) break;
                    const int y = l.partsTop - v.offset + i * 16;
                    if (!TouchesY(sub, y, y + 16)) continue;
                    s.Text(g.fontLog, KindColor(lines[static_cast<size_t>(idx)].second), 14, y + 2, lines[static_cast<size_t>(idx)].first, &clipText);
                }
                ScrollBar(s, l.partsTop, l.partsBottom, static_cast<int>(lines.size()), visible, g.partPos);
                s.Begin(clip);
            }
        } else if (g.tab == TabAssets) {
            DrawAssetsTab(s, clip, l);
        } else if (g.tab == TabBones) {
            DrawBonesTab(s, clip, l, *L);
        } else if (g.tab == TabMaterials) {
            DrawMaterialsTab(s, clip, l, *L);
        } else if (g.tab == TabOptimize) {
            DrawOptimizeTab(s, clip, l, *L);
        } else if (g.tab == TabParts && L->NativePmx()) {
            DrawExplorerRows(s, clip, l, *L);
        } else if (g.tab != TabParts) {
            const std::vector<TweakRow> rows = BuildTweakRows(g.tab);
            const int visible = VisibleRows(l);
            g.partScroll = std::max(0, std::min(g.partScroll, static_cast<int>(rows.size()) - visible));
            g.partPos = std::clamp(g.partPos, 0.0f, static_cast<float>(std::max(0, static_cast<int>(rows.size()) - visible)));
            if (inList) {
                s.Begin(sub);
                const ListView v = ViewOf(l.partsTop, l.partsBottom, g.partPos);
                for (int i = 0; i < v.count; ++i) {
                    const int idx = v.first + i;
                    if (idx >= static_cast<int>(rows.size())) break;
                    const TweakRow& row = rows[static_cast<size_t>(idx)];
                    const int y = l.partsTop - v.offset + i * kRowH;
                    if (!TouchesY(sub, y, y + kRowH)) continue;
                    if (idx == g.hoverRow && row.kind != 4 && !(row.kind == 0 && row.id < 0)) s.FillRound(RECT{8, y + 1, kPanel - 8, y + kRowH - 1}, ui::kRad, ui::kCardHi);
                    if (row.kind == 0) {
                        std::string name = row.label;
                        for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                        const bool morph = g.tab == TabMorphs && row.group.find('/') != std::string::npos;   // a side sub-group under a section
                        int tx = 14;
                        if (g.tab == TabMorphs && row.id >= 0) {   // brows / eyes / mouth / other, or a side sub-group: the fold arrow folds it
                            const bool collapsed = g.collapsedMorphs.count(row.group) != 0;
                            tx = morph ? 26 : 14;
                            Expander(s, tx, y + kRowH / 2, !collapsed, ui::kDim);
                            tx += 16;
                        }
                        {
                            // A small-caps muted caption; "reset" only when the group holds changed values.
                            const RECT headClip{tx, y, kPanel - 58, y + kRowH};
                            s.Text(g.fontSemi, ui::kSub, tx, y + 4, ClipText(name, 42), &headClip);
                        }
                        bool any = false;
                        for (size_t k = static_cast<size_t>(idx) + 1; k < rows.size() && rows[k].kind != 0; ++k)
                            if (rows[k].kind == 1 || rows[k].kind == 2 || rows[k].kind == 6) any = any || TweakChanged(rows[k].id);
                        if (row.id >= 0) s.TextRight(g.fontSmall, any ? ui::kAmber : ui::kFaint, kPanel - 16, y + 5, "reset");
                    } else if (row.kind == 4) {
                        const RECT infoClip{14, y, kPanel - 16, y + kRowH};
                        s.Text(g.fontSmall, ui::kDim, 14, y + 5, ClipText(row.label, 58), &infoClip);
                    } else if (row.kind == 5) {
                        const RECT btn{12, y + 1, kPanel - 16, y + kRowH - 1};
                        s.FillRound(btn, ui::kRad, idx == g.hoverRow ? ui::kSelect : ui::kCardHi);
                        const RECT btnClip{20, y, kPanel - 24, y + kRowH};
                        s.Text(g.fontUi, ui::kText, 20, y + 2, ClipText(row.label, 56), &btnClip);
                    } else if (row.kind == 2) {
                        const bool on = TweakChanged(row.id);
                        const bool failed = row.id >= kLayerBase && row.id < kBoneEdit && !g.gpu.layerOk(static_cast<size_t>(row.id - kLayerBase));
                        CheckBox(s, 14, y + 3, on, failed ? ui::kBad : ui::kAccent);
                        const bool wip = row.id == kBakeUpscale;   // the upscaler needs external tools: mark it clearly
                        const RECT swClip{36, y, wip ? kPanel - 58 : kPanel - 18, y + kRowH};
                        s.Text(g.fontUi, failed ? ui::kBad : ui::kText, 36, y + 2, ClipText(failed ? row.label + "  (does not compile)" : row.label, 52), &swClip);
                        if (wip) {
                            const RECT badge{kPanel - 54, y + 4, kPanel - 16, y + kRowH - 4};
                            s.FillRound(badge, ui::kRadSm, ui::kCardHi);
                            s.StrokeRound(badge, ui::kRadSm, ui::kAmber);
                            s.TextCentered(g.fontSmall, ui::kAmber, badge, "WIP");
                        }
                    } else if (row.kind == 6) {
                        DrawPresetChips(s, row.id, row.label, y);
                    } else if (g.morphEdit >= 0 && row.id == kMorphBase + g.morphEdit) {
                        // the rename box: the typed text with a caret, Enter commits (Esc restores)
                        std::string typed = g.morphEditBuf + "_";
                        const RECT box{12, y + 1, kPanel - 44, y + kRowH - 1};
                        s.FillRound(box, ui::kRad, ui::kBg);
                        s.StrokeRound(box, ui::kRad, ui::kAccent);
                        const RECT boxClip{20, y, kPanel - 52, y + kRowH};
                        s.Text(g.fontMono, ui::kText, 20, y + 3, ClipText(typed, 30), &boxClip);
                        s.TextRight(g.fontSmall, ui::kFaint, kPanel - 16, y + 4, "Enter");
                    } else {
                        DrawSliderRow(s, row.id, row.label, y);
                    }
                }
                ScrollBar(s, l.partsTop, l.partsBottom, static_cast<int>(rows.size()), visible, g.partPos);
                s.Begin(clip);
            }
        } else {
            const std::vector<PartRow> rows = BuildRows(*L);
            const int visible = VisibleRows(l);
            g.partScroll = std::max(0, std::min(g.partScroll, static_cast<int>(rows.size()) - visible));
            g.partPos = std::clamp(g.partPos, 0.0f, static_cast<float>(std::max(0, static_cast<int>(rows.size()) - visible)));
            if (inList) {
                s.Begin(sub);
                const ListView v = ViewOf(l.partsTop, l.partsBottom, g.partPos);
                for (int i = 0; i < v.count; ++i) {
                    const int idx = v.first + i;
                    if (idx >= static_cast<int>(rows.size())) break;
                    const PartRow& row = rows[static_cast<size_t>(idx)];
                    const int y = l.partsTop - v.offset + i * kRowH;
                    if (!TouchesY(sub, y, y + kRowH)) continue;
                    const bool hot = idx == g.hoverRow;
                    if (row.part < 0) {
                        if (hot) s.FillRound(RECT{8, y + 1, kPanel - 8, y + kRowH - 1}, ui::kRad, ui::kCardHi);
                        if (row.replaced) {   // the base outfit this slot replaced: kept visible, marked, no parts follow
                            const RECT repClip{14, y, kPanel - 190, y + kRowH};
                            s.Text(g.fontBold, ui::kAmber, 14, y + 3, "OUTFIT (REPLACED)", &repClip);
                            s.TextRight(g.fontSmall, ui::kDim, kPanel - 16, y + 4, "base outfit replaced by Added outfit");
                        } else {
                            // One master checkbox per group, like the Added outfit row: it shows or hides
                            // every part of the group at once; the arrow (or the row) collapses the list.
                            bool allOn = true, someOff = false;
                            int count = 0;
                            for (const auto& p : L->scene.parts) {
                                if (DisplayGroup(p) != row.group || p.underPiece) continue;
                                ++count;
                                const int pi = static_cast<int>(&p - L->scene.parts.data());
                                if (static_cast<size_t>(pi) < g.hidden.size() && g.hidden[static_cast<size_t>(pi)]) { allOn = false; someOff = true; }
                            }
                            (void)someOff;
                            const bool added = row.group == "Added outfit";
                            CheckBox(s, 14, y + 3, allOn, added ? ui::kAmber : ui::kAccent);
                            std::string name = row.group;
                            for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                            const bool collapsed = g.collapsedGroups.count(row.group) != 0;
                            const bool isAmber = added;
                            Expander(s, 34, y + kRowH / 2, !collapsed, ui::kDim);
                            const RECT gClip1{52, y, kPanel - 58, y + kRowH};
                            s.Text(g.fontSemi, isAmber ? ui::kAmber : ui::kSub, 52, y + 4, ClipText(name, 44), &gClip1);
                            s.TextRight(g.fontSmall, ui::kDim, kPanel - 16, y + 4, std::to_string(count));
                        }
                    } else {
                        const auto& p = L->scene.parts[static_cast<size_t>(row.part)];
                        const bool off = static_cast<size_t>(row.part) < g.hidden.size() && g.hidden[static_cast<size_t>(row.part)];
                        const bool ok = p.status == "resolved-base" || p.status == "resolved-mod";
                        // Missing-mod information icon: an "i" the user can click to learn which mod the
                        // part needs and why it is unavailable. Only drawn when the part's resolution
                        // failed because of a missing mod (the resolver already detected this).
                        bool hasInfoIcon = false;
                        if (!ok && (p.status == "missing-mod" || p.status == "missing-list-entry" || p.status == "missing-bundle") &&
                            (!p.modGuid.empty() || !p.modName.empty())) {
                            hasInfoIcon = true;
                            const int ix = 34, iw = 14, ih = kRowH - 6;
                            const RECT irect{ix, y + 3, ix + iw, y + 3 + ih};
                            s.FillRound(irect, ui::kRadSm, g.modInfoHoverId == p.id ? ui::kSelect : ui::kCardHi);
                            s.StrokeRound(irect, ui::kRadSm, ui::kLineHi);
                            s.TextCentered(g.fontSemi, ui::kText, irect, "i");
                            if (g.modInfoHoverId == p.id) g.modInfoIconRect = irect;
                        }
                        if (hot) {
                            s.FillRound(RECT{8, y + 1, kPanel - 8, y + kRowH - 1}, ui::kRad, ui::kSelect);
                            s.FillRound(RECT{8, y + 4, 11, y + kRowH - 4}, 1, ui::kAccent);
                        }
                        const COLORREF col = off ? ui::kDim : !ok ? ui::kBad : ui::kText;
                        const bool gizmo = !p.meshes.empty();   // every part with geometry gets the move / rotate / resize chips
                        CheckBox(s, 16, y + 3, !off, ok ? ui::kAccent : ui::kBad);
                        std::string name = p.nudeSwitch ? std::string("nude  (whole body, under clothes too)") : p.id;
                        if (!ok) name += "  (" + p.status + ")";
                        if (p.fromClothing) name += "  (added)";
                        if (gizmo && GizmoPartSelected() == row.part)
                            name += g.gizmoMode == 0 ? "  xyz" : g.gizmoMode == 1 ? "  rot" : "  size";
                        // Name and the right-aligned triangle count share the row; the chips sit at its right end.
                        // The "i" info icon sits between the checkbox and the name, so shift the name right for it.
                        const int nameX = hasInfoIcon ? 50 : 38;
                        const RECT partClip{nameX, y, gizmo ? kPanel - 164 : kPanel - 142, y + kRowH};
                        s.Text(g.fontMono, col, nameX, y + 3, ClipText(name, gizmo ? 26 : 32), &partClip);
                        const std::string tris = Count(static_cast<size_t>(row.part) < L->partTriangles.size() ? L->partTriangles[static_cast<size_t>(row.part)] : 0);
                        s.TextRight(g.fontSmall, off ? ui::kFaint : ui::kDim, kPanel - 122, y + 4, tris);
                        if (gizmo) {
                            const bool sel = GizmoPartSelected() == row.part;
                            DrawGizmoScaleChip(s, y, sel && g.gizmoMode == 2, g.hoverScaleChip == idx);
                            DrawGizmoRotateChip(s, y, sel && g.gizmoMode == 1, g.hoverRotChip == idx);
                            DrawGizmoChip(s, y, sel && g.gizmoMode == 0, g.hoverAccChip == idx);
                        }
                        DrawDeleteChip(s, y, g.hoverDeleteChip == idx);
                    }
                }
                ScrollBar(s, l.partsTop, l.partsBottom, static_cast<int>(rows.size()), visible, g.partPos);
                s.Begin(clip);
            }
        }
    }

    lap(4);
    // log --------------------------------------------------------------------------------------------------------------
    if (TouchesY(clip, l.logTop, l.logBottom)) {
        const RECT logCard{6, l.logTop, kPanel - 6, l.logBottom};
        s.FillRound(logCard, ui::kRadLg, ui::kCard);
        s.StrokeRound(logCard, ui::kRadLg, ui::kLine);
        s.Text(g.fontSemi, ui::kSub, 14, l.logTop + 5, "LOG");
        s.TextRight(g.fontSmall, g.hoverButton == 22 ? ui::kText : ui::kDim, kPanel - 14, l.logTop + 5, "clear");
        std::lock_guard<std::mutex> lk(g.logMu);
        const int lineH = 15, top = l.logTop + 26;
        const int visible = std::max(1, (l.logBottom - 4 - top) / lineH);
        g.logScroll = std::max(0, std::min(g.logScroll, static_cast<int>(g.logLines.size()) - visible));
        const int end = static_cast<int>(g.logLines.size()) - g.logScroll;
        const int start = std::max(0, end - visible);
        const RECT lc{10, top, kPanel - 10, l.logBottom - 3};
        if (g.logLines.empty()) s.Text(g.fontLog, ui::kDim, 14, top, "no activity yet", &lc);
        for (int i = start; i < end; ++i) {
            const LogLine& line = g.logLines[static_cast<size_t>(i)];
            const int y = top + (i - start) * lineH;
            s.Text(g.fontLog, ui::kFaint, 14, y, line.time, &lc);
            s.Text(g.fontLog, KindColor(line.kind), 78, y, line.text, &lc);
        }
        if (!g.logLines.empty()) {
            const int startRow = std::max(0, static_cast<int>(g.logLines.size()) - visible - g.logScroll);
            ScrollBar(s, top, l.logBottom - 3, static_cast<int>(g.logLines.size()), visible, static_cast<float>(startRow), kPanel - 10);
        }
    }

    lap(5);
    // footer -----------------------------------------------------------------------------------------------------------
    if (TouchesY(clip, l.footerTop, H)) {
        const RECT footClip{12, l.footerTop, kPanel - 10, l.footerTop + 34};
        s.Text(g.fontSmall, ui::kDim, 12, l.footerTop + 3, ClipText("E export · O open · A all · T tex · H shader · X exported", 64), &footClip);
        std::string hint = "1-9 outfit · L lib · K bones · P pose · Y physics · N shake · D reset clothing";
        const ProgSnapshot ps = GetProgSnapshot();
        if (ps.active) hint = ps.cancelRequested ? "cancelling ..." : (ps.stage.empty() ? "working ... (Esc or Cancel to stop)" : ps.stage + "  (Esc cancels)");
        else if (g.busy) hint = "working ...";
        else if (g.exporting) hint = "exporting PMX ...";
        if (L && g.hoverPart >= 0 && static_cast<size_t>(g.hoverPart) < L->scene.parts.size()) {
            const auto& p = L->scene.parts[static_cast<size_t>(g.hoverPart)];
            hint = p.id + "  ·  " + p.status;
            if (static_cast<size_t>(g.hoverPart) < L->partTriangles.size()) hint += "  ·  " + Count(L->partTriangles[static_cast<size_t>(g.hoverPart)]) + " tris";
            if (!p.modName.empty()) hint += "  ·  " + p.modName;
            if (static_cast<size_t>(g.hoverPart) < g.hidden.size() && g.hidden[static_cast<size_t>(g.hoverPart)]) hint += "  ·  hidden";
        } else if (const int acc = GizmoPartSelected(); acc >= 0 && L && static_cast<size_t>(acc) < L->scene.parts.size()) {
            hint = g.gizmoMode == 0
                ? "gizmo move  ·  drag an axis to move " + L->scene.parts[static_cast<size_t>(acc)].id + "  ·  right-click its move chip to reset  ·  Esc deselects"
                : g.gizmoMode == 1
                ? "gizmo rotate  ·  drag a ring to rotate " + L->scene.parts[static_cast<size_t>(acc)].id + "  ·  right-click its rotate chip to reset  ·  Esc deselects"
                : "gizmo resize  ·  drag a square handle along X/Y/Z  ·  right-click its resize chip to reset  ·  Esc deselects";
        } else if (!modsInfo.empty() && !L) {
            hint = modsInfo;
        }
        s.Text(g.fontSmall, ps.active ? ui::kAccent : g.busy ? ui::kAccent : g.exporting ? ui::kAmber : ui::kSub, 12, l.footerTop + 17, ClipText(hint, 64), &footClip);
    }
    s.Fill(RECT{kPanel - 1, clip.top, kPanel, clip.bottom}, ui::kLine);
    s.End();
    lap(6);
}

// A rounded fill on a raw GDI DC (no pen), for the overlay's bars.
static void FillRounded(HDC dc, const RECT& r, int radius, HBRUSH brush) {
    HGDIOBJ oldB = SelectObject(dc, brush);
    HGDIOBJ oldP = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldP);
    SelectObject(dc, oldB);
}

// The loading overlay over the 3D view: title, stage, determinate bar (or a
// sliding indeterminate chunk) and Cancel. Drawn into the viewport-sized
// comp DC (origin at the view's top-left, NOT the client's), so `card` is
// shifted left by kPanel. Esc (or Cancel) sets the flag the workers poll.
void DrawProgressOverlay(HDC dc, int clientW, int clientH) {
    const ProgSnapshot ps = GetProgSnapshot();
    if (!ps.active) return;
    const RECT client = ProgOverlayRect(clientW, clientH);
    // The comp DC is viewport-sized: its (0,0) is kPanel, so shift the card.
    const RECT card{client.left - kPanel, client.top, client.right - kPanel, client.bottom};
    if (card.right <= card.left || card.bottom <= card.top) return;
    // The card is a rounded panel; its corners show the view behind (raw GDI has no alpha).
    HBRUSH vs = CreateSolidBrush(ui::kCard);
    HPEN border = CreatePen(PS_SOLID, 1, ui::kLine);
    HGDIOBJ olds = SelectObject(dc, vs);
    HGDIOBJ oldp = SelectObject(dc, border);
    RoundRect(dc, card.left, card.top, card.right, card.bottom, 12, 12);
    SelectObject(dc, olds);
    SelectObject(dc, oldp);
    DeleteObject(vs);
    DeleteObject(border);
    auto text = [&](HFONT font, COLORREF color, int x, int y, const std::string& s) {
        HGDIOBJ old = SelectObject(dc, font);
        SetTextColor(dc, color);
        SetBkMode(dc, TRANSPARENT);
        SetTextAlign(dc, TA_LEFT | TA_TOP);
        const std::wstring w = Utf8ToWide(ClipText(s, 52));
        ExtTextOutW(dc, x, y, ETO_CLIPPED, &card, w.c_str(), static_cast<UINT>(w.size()), nullptr);
        SelectObject(dc, old);
    };
    text(g.fontSemi, ui::kText, card.left + 14, card.top + 10, ps.title);
    text(g.fontSmall, ps.cancelRequested ? ui::kAmber : ui::kSub, card.left + 14, card.top + 32,
         ps.cancelRequested ? std::string("cancelling...") : (ps.stage.empty() ? std::string("working...") : ps.stage));
    // Bar.
    const RECT bar{card.left + 14, card.top + 56, card.right - 14, card.top + 68};
    HBRUSH track = CreateSolidBrush(ui::kLine);
    FillRounded(dc, bar, 6, track);
    DeleteObject(track);
    if (ps.frac >= 0.0) {
        const double f = std::clamp(ps.frac, 0.0, 1.0);
        if (f > 0.001) {
            RECT fill{bar.left, bar.top, bar.left + static_cast<int>((bar.right - bar.left) * f), bar.bottom};
            HBRUSH acc = CreateSolidBrush(ui::kAccent);
            FillRounded(dc, fill, 6, acc);
            DeleteObject(acc);
        }
    } else {
        const double w = static_cast<double>(bar.right - bar.left);
        const double chunk = w * 0.28;
        const double t = static_cast<double>(GetTickCount64() % 1200) / 1200.0;
        const double x = t * (w + chunk) - chunk;
        RECT seg{static_cast<int>(bar.left + x), bar.top, static_cast<int>(bar.left + x + chunk), bar.bottom};
        RECT clipped;
        if (IntersectRect(&clipped, &seg, &bar)) {
            HBRUSH acc = CreateSolidBrush(ui::kAccent);
            FillRounded(dc, clipped, 6, acc);
            DeleteObject(acc);
        }
    }
    // Percent on the left, Cancel on the right.
    char pct[16] = {0};
    if (ps.frac >= 0.0) std::snprintf(pct, sizeof pct, "%d%%", static_cast<int>(std::lround(ps.frac * 100.0)));
    else std::snprintf(pct, sizeof pct, "%%");
    text(g.fontSmall, ui::kSub, card.left + 14, card.top + 76, pct);
    text(g.fontSmall, ui::kDim, card.left + 60, card.top + 76, "Esc cancels");
    const RECT cancel = ProgCancelRect(card);
    HBRUSH cb = CreateSolidBrush(ps.cancelRequested ? ui::kCard : (g.progHoverCancel ? ui::kSelect : ui::kCardHi));
    HPEN cp = CreatePen(PS_SOLID, 1, ui::kLine);
    HGDIOBJ ob = SelectObject(dc, cb);
    HGDIOBJ op = SelectObject(dc, cp);
    RoundRect(dc, cancel.left, cancel.top, cancel.right, cancel.bottom, 6, 6);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(cb);
    DeleteObject(cp);
    {
        HGDIOBJ old = SelectObject(dc, g.fontUi);
        SetTextColor(dc, ps.cancelRequested ? ui::kFaint : ui::kText);
        SetBkMode(dc, TRANSPARENT);
        std::wstring w = L"Cancel";
        RECT t = cancel;
        DrawTextW(dc, w.data(), static_cast<int>(w.size()), &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, old);
    }
}

void Paint(HWND hwnd) {
    // The area to paint as separate rectangles (rcPaint is only their bounding box, which would redraw all the panel between a hovered
    // row and the footer): read before BeginPaint, which clears it.
    std::vector<RECT> parts;
    if (HRGN rgn = CreateRectRgn(0, 0, 0, 0)) {
        if (GetUpdateRgn(hwnd, rgn, FALSE) > NULLREGION) {
            const DWORD bytes = GetRegionData(rgn, 0, nullptr);
            std::vector<char> buf(bytes);
            if (bytes && GetRegionData(rgn, bytes, reinterpret_cast<RGNDATA*>(buf.data()))) {
                const RGNDATA* rd = reinterpret_cast<const RGNDATA*>(buf.data());
                const RECT* r = reinterpret_cast<const RECT*>(rd->Buffer);
                parts.assign(r, r + rd->rdh.nCount);
            }
        }
        DeleteObject(rgn);
    }
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    if (parts.empty() || parts.size() > 12) parts.assign(1, ps.rcPaint);   // a complex region: its bounding box will do
    RECT rc;
    GetClientRect(hwnd, &rc);
    const int W = std::max<int>(0, static_cast<int>(rc.right) - kPanel), H = rc.bottom;
    const double tPaint = NowMs();
    const RECT viewport{kPanel, 0, rc.right, rc.bottom};
    const RECT panelRect{0, 0, kPanel, H};
    bool viewDamaged = false;
    for (const RECT& p : parts) { RECT t; viewDamaged = viewDamaged || IntersectRect(&t, &p, &viewport) != 0; }
    const bool renderNeeded = g.dirty || g.fw != W || g.fh != H;
    if (renderNeeded) {
        { cbtime::Scope s("UI: Paint/Render"); Render(W, H); }
        g.dirty = false;
        g.prof.render += NowMs() - tPaint;
        ++g.prof.renders;
    }
    const double tBlit = NowMs();
    const bool overlayActive = GetProgSnapshot().active;
    if ((viewDamaged || renderNeeded) && !g.frame.empty() && g.fw == W && g.fh == H && W > 0 && H > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        // Compose the frame + the loading card (or the diagnostic strip + legend) into an off-screen DC, then blit once: the picture
        // underneath never flashes bare between two passes.
        static HDC compDc = nullptr;
        static HBITMAP compBmp = nullptr;
        static HGDIOBJ compOld = nullptr;
        static int compW = 0, compH = 0;
        if (compDc && (compW != W || compH != H)) {
            SelectObject(compDc, compOld);
            DeleteObject(compBmp);
            DeleteDC(compDc);
            compDc = nullptr; compBmp = nullptr; compOld = nullptr;
        }
        if (!compDc) {
            HDC screen = GetDC(nullptr);
            compDc = CreateCompatibleDC(screen);
            compBmp = CreateCompatibleBitmap(screen, W, H);
            ReleaseDC(nullptr, screen);
            if (compDc && compBmp) {
                compOld = SelectObject(compDc, compBmp);
                compW = W; compH = H;
            }
        }
        if (compDc && compBmp) {
            StretchDIBits(compDc, 0, 0, W, H, 0, 0, W, H, g.frame.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            if (overlayActive) {
                DrawProgressOverlay(compDc, static_cast<int>(rc.right), H);
            } else {
                // The diagnostic mode strip and legend: drawn here, on the off-screen DC, so the window never shows a
                // partially drawn strip (the BeginPaint DC is clipped to the invalidation region).
                if (W > 100 && H > 120) {
                    DrawModeLegend(compDc, 0, W, H);
                    DrawModeStrip(compDc, 0, W, H);
                }
            }
            BitBlt(dc, kPanel, 0, W, H, compDc, 0, 0, SRCCOPY);
        } else {
            StretchDIBits(dc, kPanel, 0, W, H, 0, 0, W, H, g.frame.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            if (overlayActive) DrawProgressOverlay(dc, static_cast<int>(rc.right), H);
            else if (W > 100 && H > 120) {
                DrawModeLegend(dc, kPanel, W, H);
                DrawModeStrip(dc, kPanel, W, H);
            }
        }
    }
    const double tPanel = NowMs();
    g.prof.blit += tPanel - tBlit;
    // The panel is drawn off screen, only where it changed, then copied.
    if (g.panel.Resize(kPanel, H)) {   // new surface: blank, so all of it is drawn, though only the damaged part needs showing
        DrawPanel(g.panel, panelRect);
        for (const RECT& p : parts) { RECT t; if (IntersectRect(&t, &p, &panelRect)) g.panel.Present(dc, t, t.left, t.top); }
    } else {
        for (const RECT& p : parts) {
            RECT t;
            if (!IntersectRect(&t, &p, &panelRect)) continue;
            const double tDraw = NowMs();
            DrawPanel(g.panel, t);
            const double tCopy = NowMs();
            g.prof.panelDraw += tCopy - tDraw;
            g.panel.Present(dc, t, t.left, t.top);
            g.prof.panelCopy += NowMs() - tCopy;
        }
    }
    g.prof.panel += NowMs() - tPanel;
    ++g.prof.paints;
    EndPaint(hwnd, &ps);
}

void ResetView(float yaw) { g.cam = {}; g.cam.yawDeg = yaw; g.dirty = true; InvalidateRect(g.hwnd, nullptr, FALSE); }

void ShowAll() {
    g.hidden.assign(g.hidden.size(), 0);
    g.deletedParts.clear();   // "show every part" also brings back rows deleted with the x chip
    g.soloPart = -1;
    for (auto L = Current(); L; L = nullptr)
        for (size_t i = 0; i < L->scene.parts.size(); ++i)
            if (L->scene.parts[i].id.find(".shoes") != std::string::npos) L->scene.parts[i].visibleInPreview = true;
    ReshapeNow(true);
    g.dirty = true;
    Log("showing every part");
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

void ToggleIssues() {
    g.showIssues = !g.showIssues;
    g.partScroll = 0;
    g.partPos = 0;
    g.hoverRow = g.hoverPart = -1;
    InvalidatePanel();
}

void ExportFolderIfNeeded() {
    // kept separate so the WM_KEYDOWN / button paths read the same
    StartExport();
}

void OpenCard() {
    std::string c = PickCard(g.hwnd);
    if (!c.empty()) {
        g.cam = {};
        {
            std::lock_guard<std::recursive_mutex> lk(g.mu);
            g.clothingPins.clear();   // a fresh card is a fresh workspace: imported clothing does not carry over
        }
        StartLoad(c, -1);
    }
}

// A Koikatsu Coordinate (outfit) file dropped on a loaded character: in-memory
// overwrite of the outfit on screen (the card on disk is never saved), pinned
// to that slot (see StartLoad). mode: 0 = import as clothing (the clothing
// merge; hair worn as accessories is kept), 1 = import as coordinate (the
// file's coordinate replaces the slot wholesale, verbatim, including hair and
// other accessories).
void PinOutfitFile(const std::string& path, int mode) {
    std::shared_ptr<Loaded> L = Current();
    if (!L || g.cardPath.empty()) { Log("open a character first, then drop the coordinate file", LogKind::Warn); return; }
    if (g.busy) { Log("still loading; wait for it to finish", LogKind::Warn); return; }
    card::ClothingFile cl;
    try {
        cl = card::LoadClothingFile(path);
        if (!cl.supported) { Log(cl.supportNote, LogKind::Error); return; }
    } catch (const std::exception& e) {
        Log(std::string("not a valid outfit file: ") + e.what(), LogKind::Error);
        return;
    }
    const std::string name = cl.displayName().empty() ? fileio::FileName(path) : cl.displayName();
    {
        std::lock_guard<std::recursive_mutex> lk(g.mu);
        ClothingPin pin;
        pin.path = path;
        pin.name = name + (mode == 1 ? std::string(" (coordinate)") : std::string());
        pin.mode = mode;
        pin.srcOutfit = -1;
        pin.dstOutfit = L->outfit;   // the outfit on screen
        g.clothingPins.assign(1, std::move(pin));   // Replace All / Coordinate: one source, the classic full overwrite
    }
    g.cam = {};
    if (mode == 1)
        Log("coordinate import: whole coordinate from " + name + " (replaces the outfit on screen, including accessories; in memory only)", LogKind::Info);
    else
        Log("coordinate import (as clothing): outfit contents of " + name + " (your character's identity, other outfits and hair accessories stay untouched; in memory only)", LogKind::Info);
    StartLoad(g.cardPath, L->outfit, true);
}

// The drop-time question for a Koikatsu Coordinate (outfit) file: clothing
// import or coordinate import. CARDBRIDGE_COORDINATE_MODE=clothing|coordinate|cancel
// skips the dialog in scripted runs (an unknown value shows the dialog).
// Whether a dropped Coordinate (outfit) file may merge onto the outfit on screen right now.
// Without a loaded, idle character there is no recipient, so the import buttons are not offered.
static bool CanImportCoordinateNow() {
    if (g.cardPath.empty()) return false;   // no target character on screen
    if (g.busy.load()) return false;        // its load is still running
    return Current() != nullptr;
}

void ShowCoordinateImportDialog(const std::string& path) {
    const char* envMode = std::getenv("CARDBRIDGE_COORDINATE_MODE");
    if (envMode && *envMode) {
        const std::string m = envMode;
        if (m == "clothing") { PinOutfitFile(path, 0); return; }
        if (m == "coordinate") { PinOutfitFile(path, 1); return; }
        if (m == "selective") { SelectiveOpen(path); return; }   // the per-component preview window
        // "cancel" (or anything else, e.g. "open", which makes no sense for an outfit file): nothing changes.
        Log("coordinate import cancelled", LogKind::Info);
        return;
    }
    // Name the source in the dialog when it parses; fall back to the file name when it does not.
    std::string who;
    try {
        card::ClothingFile cl = card::LoadClothingFile(path);
        who = cl.displayName().empty() ? fileio::FileName(path) : cl.displayName();
    } catch (const std::exception&) {
        who = fileio::FileName(path);
    }
    const std::wstring wWho = Utf8ToWide(who), wFile = Utf8ToWide(fileio::FileName(path));
    const bool canImport = CanImportCoordinateNow();
    const bool busy = g.busy.load();
    std::wstring instruction, content;
    if (canImport) {
        instruction = L"How should \"" + wFile + L"\" be imported?";
        content =
            L"This looks like a Koikatsu Coordinate saved from the maker (an outfit file named \"" + wWho + L"\").\n"
            L"The import goes to the outfit on screen. None of the choices writes the card to disk.\n"
            L"\n"
            L"Import as Clothing (Replace All):\n"
            L"   Extracts this coordinate's outfit - clothes, accessories and makeup - and merges them\n"
            L"   onto the outfit on screen with the outfit import. Your character keeps their identity, face, body,\n"
            L"   personality, every other outfit and the hair worn as accessories.\n"
            L"\n"
            L"Import as Coordinate:\n"
            L"   Replaces the outfit on screen with the whole coordinate, exactly as saved - clothes, accessories,\n"
            L"   makeup and their settings. Accessories are replaced too (including hair worn as accessories).\n"
            L"   Your character's identity is not imported either way.\n"
            L"\n"
            L"Selective Import...:\n"
            L"   Opens a window with three live 3D views (your character, the imported source, and the proposed\n"
            L"   result) plus a per-component picker: add or replace individual clothes and accessories, keep your\n"
            L"   own, or skip the source's. Nothing is applied until you press Apply.";
    } else if (busy) {
        instruction = L"\"" + wFile + L"\" cannot be imported yet";
        content =
            L"This looks like a Koikatsu Coordinate saved from the maker (an outfit file named \"" + wWho + L"\").\n"
            L"The character on screen is still loading; wait for it to finish and drop the file again to import.\n"
            L"\n"
            L"The card is not written to disk either way.";
    } else {
        instruction = L"\"" + wFile + L"\" cannot be imported yet";
        content =
            L"This looks like a Koikatsu Coordinate saved from the maker (an outfit file named \"" + wWho + L"\").\n"
            L"No character is on screen to import onto. Open one first (the Open button or Ctrl+O),\n"
            L"then drop this file again - the import choices will be offered then.\n"
            L"\n"
            L"The card is not written to disk either way.";
    }
    enum { kImportClothing = 101, kImportCoordinate = 102, kSelectiveImport = 103 };
    TASKDIALOG_BUTTON importBtns[3] = {
        {kImportClothing, L"Import as Clothing (Replace All)"},
        {kImportCoordinate, L"Import as Coordinate"},
        {kSelectiveImport, L"Selective Import..."},
    };
    const TASKDIALOG_BUTTON* btns = importBtns;
    const UINT btnCount = canImport ? 3u : 0u;
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = g.hwnd;
    cfg.pszWindowTitle = L"CardBridge";
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    cfg.pszMainInstruction = instruction.c_str();
    cfg.pszContent = content.c_str();
    cfg.nDefaultButton = kImportClothing;
    cfg.cButtons = btnCount;
    cfg.pButtons = canImport ? btns : nullptr;
    int pressed = 0;
    if (TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr) != S_OK) pressed = 0;
    switch (pressed) {
    case kImportClothing: PinOutfitFile(path, 0); return;
    case kImportCoordinate: PinOutfitFile(path, 1); return;
    case kSelectiveImport: SelectiveOpen(path); return;
    default:
        Log("coordinate import cancelled; the current character is unchanged", LogKind::Info);
        return;
    }
}

// Picking a slot is the same reload Left/Right does, just aimed. The reload
// reapplies the outfit file only when the picked slot is its pinned one, so
// every other slot shows the card's own clothing (StartLoad).
void ChooseOutfit(int index) {
    std::shared_ptr<Loaded> L = Current();
    if (!L || g.busy || g.cardPath.empty()) return;
    if (index < 0 || index >= L->outfits || index == L->outfit) return;
    StartLoad(g.cardPath, index, true);
}

// Drops the imported outfit file: the current outfit is re-assembled from the
// card's own clothes. The card on disk is never saved, so this only clears the
// in-memory override; the next visit to the pinned slot is the card default too.
void ResetClothing() {
    std::shared_ptr<Loaded> L = Current();
    if (!L || g.cardPath.empty()) return;
    if (g.busy) { Log("still loading; wait for it to finish", LogKind::Warn); return; }
    std::string name;
    {
        std::lock_guard<std::recursive_mutex> lk(g.mu);
        if (g.clothingPins.empty()) return;
        name = ClothingDisplayName();
        g.clothingPins.clear();
    }
    Log("clothing reset to the card's own outfit" + (name.empty() ? std::string() : " (dropped " + name + ")"), LogKind::Good);
    g.cam = {};
    StartLoad(g.cardPath, L->outfit, true);
}

// Moves the imported outfit to the next/previous outfit slot and shows it
// there, without re-dropping the file (the card is reloaded from disk and the
// file re-applied to the new slot).
void MoveClothing(int delta) {
    std::shared_ptr<Loaded> L = Current();
    if (!L || g.cardPath.empty()) return;
    if (g.busy) { Log("still loading; wait for it to finish", LogKind::Warn); return; }
    int target = -1;
    std::string name;
    {
        std::lock_guard<std::recursive_mutex> lk(g.mu);
        if (g.clothingPins.empty()) return;
        name = ClothingDisplayName();
        target = g.clothingPins.back().dstOutfit + delta;
        if (target < 0 || target >= L->outfits) return;
        for (ClothingPin& pin : g.clothingPins) pin.dstOutfit = target;   // move every applied layer to the slot
    }
    Log("clothing moved to outfit " + std::to_string(target + 1) + (name.empty() ? std::string() : " (" + name + ")"), LogKind::Good);
    StartLoad(g.cardPath, target, true);
}

