#include "ui/AlchemyPanel.h"

#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

#include "Config.h"
#include "alchemy/AlchemyData.h"
#include "alchemy/QuickBrew.h"
#include "alchemy/RecipeService.h"

namespace QuickAlchemy::UI {

namespace {

std::string ToLowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needleLower)
{
    if (needleLower.empty())
        return true;
    return ToLowerAscii(haystack).find(needleLower) != std::string::npos;
}

bool MatchesSearch(const RecipeView& r, const std::string& queryLower)
{
    if (queryLower.empty())
        return true;
    if (ContainsCaseInsensitive(r.name, queryLower))
        return true;
    if (ContainsCaseInsensitive(r.usage, queryLower))
        return true;
    if (ContainsCaseInsensitive(r.baseName, queryLower))
        return true;
    for (const auto& ing : r.ingredients) {
        if (ContainsCaseInsensitive(ing.name, queryLower))
            return true;
    }
    return false;
}

void DrawContainerCountCell(
    const char* containerLabel,
    bool available,
    const ContainerHerbCounts& counts,
    bool hasFreshState,
    bool hasDriedState)
{
    if (!available) {
        ImGui::TextDisabled("-");
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::TextDisabled("%s暂不可用", containerLabel);
            ImGui::EndTooltip();
        }
        return;
    }

    const int total = counts.Total();
    if (total > 0) {
        ImGui::Text("%d", total);
    } else {
        ImGui::TextDisabled("0");
    }

    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::Text("%s明细（共 %d）", containerLabel, total);
        ImGui::Separator();
        if (hasFreshState) {
            ImGui::Text("新鲜：%d", counts.fresh);
        }
        if (hasDriedState) {
            ImGui::Text("晒干：%d", counts.dried);
        }
        if (counts.decayed > 0) {
            ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.25f, 1.0f), "变质：%d", counts.decayed);
        }
        ImGui::EndTooltip();
    }
}

} // namespace

void DrawAlchemyPanel(bool* pOpen)
{
    static char searchBuf[256] = "";
    static uint32_t selectedRecipeId = 0;
    static int brewCount = 1;

    const AlchemySnapshot snap = RecipeService::GetSnapshotCopy();
    Config cfg = GetConfigSnapshot();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 center = vp->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(1080.0f, 680.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(820.0f, 460.0f), ImVec2(1680.0f, 1000.0f));

    if (!ImGui::Begin("快捷炼金面板###KCD2QuickAlchemy", pOpen, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    // ---- Top search & filter bar ----
    ImGui::SetNextItemWidth(320.0f);
    ImGui::InputTextWithHint("##SearchRecipe", "搜索药水名 / 效果 / 草药名 / 基底...", searchBuf, sizeof(searchBuf));

    ImGui::SameLine();
    if (ImGui::Button("清空")) {
        searchBuf[0] = '\0';
    }

    bool filterChanged = false;
    ImGui::SameLine();
    if (ImGui::Checkbox("仅已学会", &cfg.showOnlyLearned)) {
        filterChanged = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("仅可炼制", &cfg.showOnlyCraftable)) {
        filterChanged = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("优先新鲜草药", &cfg.preferFreshHerbs)) {
        filterChanged = true;
    }
    if (filterChanged) {
        UpdateUiFilters(cfg.showOnlyLearned, cfg.showOnlyCraftable, cfg.preferFreshHerbs);
    }
    ImGui::SameLine();
    if (ImGui::Button("刷新")) {
        RecipeService::RequestRefresh();
    }

    // Status summary line
    const int extraYieldDisplay =
        static_cast<int>(std::floor(snap.rules.alaMod.Eval(static_cast<float>(1 + snap.rules.bundleAlchemistBonus)))) - 1;
    const float apqBonusDisplay = snap.rules.apqMod.Eval(1.0f) - 1.0f;
    ImGui::TextDisabled("炼金等级进度: %d%% | 天赋加成: 额外产出 +%d 瓶 | 品质容错 +%0.2f | 夜间黑魔法 +%0.2f | 秘中之秘: %s",
                        snap.rules.alchemySkillPercent,
                        (std::max)(extraYieldDisplay, 0),
                        apqBonusDisplay,
                        snap.rules.bapBonus,
                        snap.rules.hasSecretOfSecrets ? "已解锁" : "未解锁");
    ImGui::Separator();

    const std::string queryLower = ToLowerAscii(std::string(searchBuf));

    std::vector<const RecipeView*> filtered;
    filtered.reserve(snap.recipes.size());
    for (const auto& r : snap.recipes) {
        if (cfg.showOnlyLearned && !r.learned)
            continue;
        if (cfg.showOnlyCraftable && r.maxCraftableWithStorage <= 0)
            continue;
        if (!MatchesSearch(r, queryLower))
            continue;
        filtered.push_back(&r);
    }

    // Ensure valid selection
    const RecipeView* selected = nullptr;
    for (const auto* r : filtered) {
        if (r->recipeId == selectedRecipeId) {
            selected = r;
            break;
        }
    }
    if (!selected && !filtered.empty()) {
        selected = filtered.front();
        selectedRecipeId = selected->recipeId;
    }

    const float availW = ImGui::GetContentRegionAvail().x;
    const float leftW = (std::max)(260.0f, availW * 0.36f);

    // ---- Left pane: recipe list ----
    ImGui::BeginChild("##RecipeList", ImVec2(leftW, 0.0f), ImGuiChildFlags_Borders);
    if (filtered.empty()) {
        ImGui::TextDisabled("没有匹配的炼金配方。");
    } else {
        for (const auto* r : filtered) {
            const bool isSelected = (r->recipeId == selected->recipeId);
            std::string label;
            if (!r->learned)
                label += "[未学] ";
            label += r->name;
            if (r->maxCraftable > 0) {
                if (r->maxCraftableWithStorage > r->maxCraftable) {
                    label += "  (可炼 " + std::to_string(r->maxCraftable) + " / 含储 " + std::to_string(r->maxCraftableWithStorage) + ")";
                } else {
                    label += "  (可炼 " + std::to_string(r->maxCraftable) + ")";
                }
            } else if (r->maxCraftableWithStorage > 0) {
                label += "  (可补 " + std::to_string(r->maxCraftableWithStorage) + ")";
            } else {
                label += "  (缺料)";
            }
            label += "##rec_" + std::to_string(r->recipeId);

            bool pushedColor = false;
            if (r->maxCraftableWithStorage == 0) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.62f, 0.62f, 1.0f));
                pushedColor = true;
            } else if (r->maxCraftable == 0) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.82f, 0.42f, 1.0f));
                pushedColor = true;
            }

            if (ImGui::Selectable(label.c_str(), isSelected)) {
                selectedRecipeId = r->recipeId;
                selected = r;
                brewCount = 1;
            }

            if (pushedColor)
                ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // ---- Right pane: recipe details + one-click brew ----
    ImGui::BeginChild("##RecipeDetails", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
    if (!selected) {
        ImGui::TextDisabled("请从左侧选择一个配方。");
    } else {
        ImGui::Text("%s", selected->name.c_str());
        ImGui::SameLine();
        if (selected->learned) {
            ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.45f, 1.0f), "[已学会]");
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.30f, 1.0f), "[未学会]");
        }

        if (!selected->usage.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.84f, 0.84f, 1.0f));
            ImGui::TextWrapped("%s", selected->usage.c_str());
            ImGui::PopStyleColor();
        }

        const int maxCraftBag = selected->maxCraftable;
        const int maxCraftAll = selected->maxCraftableWithStorage;
        brewCount = (maxCraftAll <= 0) ? 1 : std::clamp(brewCount, 1, maxCraftAll);

        ImGui::Spacing();
        ImGui::Text("基底液体：%s    |    背包可炼：%d 次    |    含马包/仓库：%d 次",
                    selected->baseName.c_str(), maxCraftBag, maxCraftAll);

        ImGui::Spacing();
        const std::string reqHeader = (brewCount > 1)
            ? ("需求(x" + std::to_string(brewCount) + ")###ReqCol")
            : "需求###ReqCol";

        if (ImGui::BeginTable("##IngTable", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("所需材料", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(reqHeader.c_str(), ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("新鲜", ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("晒干", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("马包", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("仓库", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("操作", ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableHeadersRow();

            for (size_t idx = 0; idx < selected->ingredients.size(); ++idx) {
                const auto& ing = selected->ingredients[idx];
                ImGui::TableNextRow();
                const int needed = ing.NeededForBatches(brewCount);
                const bool bagEnough = ing.TotalAvailable() >= needed;
                const bool canRestock = ing.CanRestockForBatches(brewCount);
                const bool hasFreshState = !ing.isZeroDecayHerb;
                const bool hasDriedState = ing.hasDriedVariant || ing.isZeroDecayHerb;

                ImGui::TableSetColumnIndex(0);
                if (bagEnough)
                    ImGui::Text("%s", ing.name.c_str());
                else if (canRestock)
                    ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.35f, 1.0f), "%s", ing.name.c_str());
                else
                    ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.40f, 1.0f), "%s", ing.name.c_str());

                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%d", needed);
                if (brewCount > 1 && ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::Text("单次 %d × %d 份 = %d", ing.requiredQty, brewCount, needed);
                    ImGui::EndTooltip();
                }

                ImGui::TableSetColumnIndex(2);
                if (!hasFreshState) {
                    ImGui::TextDisabled("-");
                } else if (ing.decayedCount > 0) {
                    if (ing.freshCount == 0)
                        ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.25f, 1.0f), "%d / 变质%d", ing.freshCount, ing.decayedCount);
                    else
                        ImGui::Text("%d / 变质%d", ing.freshCount, ing.decayedCount);
                } else {
                    ImGui::Text("%d", ing.freshCount);
                }

                ImGui::TableSetColumnIndex(3);
                if (hasDriedState)
                    ImGui::Text("%d", ing.driedCount);
                else
                    ImGui::TextDisabled("-");

                ImGui::TableSetColumnIndex(4);
                DrawContainerCountCell("马包", snap.hasHorseInventory, ing.horse, hasFreshState, hasDriedState);

                ImGui::TableSetColumnIndex(5);
                DrawContainerCountCell("仓库", snap.hasStashInventory, ing.stash, hasFreshState, hasDriedState);

                ImGui::TableSetColumnIndex(6);
                if (canRestock) {
                    const int shortfall = ing.ShortfallForBatches(brewCount);
                    ImGui::PushID(static_cast<int>(idx));
                    if (ImGui::SmallButton("补齐")) {
                        QuickBrew::QueueRestockIngredient(
                            selected->recipeId, ing.freshGuid, brewCount, cfg.preferFreshHerbs);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::Text("从马包/仓库补齐 %d 个到背包（优先马包）", shortfall);
                        ImGui::EndTooltip();
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }

        // ---- One-Click Alchemy Box ----
        ImGui::Spacing();
        ImGui::SeparatorText("一键炼金");

        ImGui::BeginDisabled(maxCraftAll <= 0);
        if (ImGui::Button("-")) {
            brewCount = (std::max)(1, brewCount - 1);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f);
        if (ImGui::InputInt("##BrewQty", &brewCount, 0, 0)) {
            brewCount = std::clamp(brewCount, 1, (std::max)(1, maxCraftAll));
        }
        ImGui::SameLine();
        if (ImGui::Button("+")) {
            brewCount = (std::min)(maxCraftAll, brewCount + 1);
        }
        ImGui::SameLine();
        if (ImGui::Button("x1")) brewCount = (std::min)(maxCraftAll, 1);
        ImGui::SameLine();
        if (ImGui::Button("x5")) brewCount = (std::min)(maxCraftAll, 5);
        ImGui::SameLine();
        if (ImGui::Button("x10")) brewCount = (std::min)(maxCraftAll, 10);
        ImGui::SameLine();
        if (ImGui::Button("最大")) brewCount = maxCraftAll;
        ImGui::EndDisabled();

        const bool bagEnoughForBrew = (maxCraftAll > 0 && maxCraftBag >= brewCount);
        const bool canRestockAllForBrew = (maxCraftAll > 0 && !bagEnoughForBrew && maxCraftAll >= brewCount);

        if (bagEnoughForBrew) {
            const BrewPlanPreview preview =
                ComputeVanillaBrewPlan(*selected, snap.rules, brewCount, cfg.preferFreshHerbs);

            if (preview.valid) {
                ImGui::Text("预计产出：共 %d 瓶，+%d 炼金经验",
                            preview.totalBottles,
                            static_cast<int>(std::lround(preview.totalXP)));
                for (const auto& out : preview.outputs) {
                    ImGui::BulletText("%s · %s  x%d 瓶",
                                      out.productName.c_str(),
                                      QualityLabelCN(out.qualityTier),
                                      out.bottleCount);
                }

                std::string costSummary = "预计消耗：";
                for (size_t i = 0; i < preview.herbCosts.size(); ++i) {
                    const auto& c = preview.herbCosts[i];
                    if (i > 0) costSummary += "，";
                    costSummary += c.name + " ";
                    bool needPlus = false;
                    if (c.freshUsed > 0) {
                        costSummary += "新鲜x" + std::to_string(c.freshUsed);
                        needPlus = true;
                    }
                    if (c.driedUsed > 0) {
                        if (needPlus) costSummary += "+";
                        costSummary += "晒干x" + std::to_string(c.driedUsed);
                        needPlus = true;
                    }
                    if (c.decayedUsed > 0) {
                        if (needPlus) costSummary += "+";
                        costSummary += "变质x" + std::to_string(c.decayedUsed);
                    }
                }
                ImGui::TextWrapped("%s", costSummary.c_str());

                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.48f, 0.24f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.60f, 0.31f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.40f, 0.20f, 1.0f));
                if (ImGui::Button("一键炼制", ImVec2(180.0f, 36.0f))) {
                    QuickBrew::QueueBrew(selected->recipeId, preview.actualBatches, cfg.preferFreshHerbs);
                }
                ImGui::PopStyleColor(3);
            }
        } else if (canRestockAllForBrew) {
            ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.35f, 1.0f),
                               "背包材料不足以炼制 %d 份，但马包/仓库总量足够，可一键补齐。",
                               brewCount);
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.42f, 0.66f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.26f, 0.52f, 0.78f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.16f, 0.34f, 0.54f, 1.0f));
            if (ImGui::Button("一键补齐全部缺料", ImVec2(200.0f, 36.0f))) {
                QuickBrew::QueueRestockRecipe(selected->recipeId, brewCount, cfg.preferFreshHerbs);
            }
            ImGui::PopStyleColor(3);
        } else {
            ImGui::TextDisabled("当前背包、马包与仓库草药均不足以炼制此配方。");
        }

        // ---- Vanilla Steps ----
        ImGui::Spacing();
        ImGui::SeparatorText("原版炼制步骤");
        if (selected->steps.empty()) {
            ImGui::TextDisabled("无文字步骤");
        } else {
            ImGui::BeginChild("##StepsScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
            for (size_t i = 0; i < selected->steps.size(); ++i) {
                ImGui::TextWrapped("%zu. %s", i + 1, selected->steps[i].c_str());
                ImGui::Spacing();
            }
            ImGui::EndChild();
        }
    }
    ImGui::EndChild();

    ImGui::End();
}

} // namespace QuickAlchemy::UI
