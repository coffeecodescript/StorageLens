#pragma once
#include <imgui.h>
#include "Scanner.h"
#include "Utils.h"
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <limits>

class TreemapRenderer {
public:
    FileCategory activeFilter = FileCategory::Folder;
    FileNode* hoveredNode = nullptr;
    FileNode* selectedNode = nullptr;
    FileNode* currentRoot = nullptr;
    bool useLogScale = false;
    ImVec2 hoveredMin{};
    ImVec2 hoveredMax{};

    void ResetView(FileNode* root = nullptr) {
        hoveredNode = nullptr;
        selectedNode = nullptr;
        currentRoot = root;
    }

    ImU32 GetCategoryColor(FileCategory category, bool isFolder) const {
        switch (category) {
            case FileCategory::Video:
                return isFolder ? IM_COL32(55, 75, 110, 230) : IM_COL32(142, 184, 255, 255);
            case FileCategory::Image:
                return isFolder ? IM_COL32(70, 92, 40, 230) : IM_COL32(160, 210, 94, 255);
            case FileCategory::Document:
                return isFolder ? IM_COL32(18, 36, 110, 230) : IM_COL32(41, 82, 255, 255);
            case FileCategory::Developer:
                return isFolder ? IM_COL32(72, 8, 54, 230) : IM_COL32(160, 19, 121, 255);
            case FileCategory::Archive:
                return isFolder ? IM_COL32(110, 16, 0, 230) : IM_COL32(255, 36, 0, 255);
            case FileCategory::Temporary:
                return isFolder ? IM_COL32(60, 110, 0, 230) : IM_COL32(144, 255, 0, 255);
            default:
                return isFolder ? IM_COL32(85, 85, 92, 230) : IM_COL32(219, 219, 219, 255);
        }
    }

    std::string FormatSize(DWORDLONG bytes) const {
        return ::FormatSize(bytes);
    }

    void Draw(ImDrawList* draw_list, FileNode* rootNode, ImVec2 p0, ImVec2 p1) {
        hoveredNode = nullptr;
        if (!rootNode) return;
        if (!currentRoot) currentRoot = rootNode;

        draw_list->PushClipRect(p0, p1, true);
        DrawSquarified(draw_list, currentRoot->children, p0, p1, 0);
        draw_list->PopClipRect();

        if (hoveredNode) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                selectedNode = hoveredNode;
            }
            if (hoveredNode->isFolder && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                currentRoot = hoveredNode;
                selectedNode = hoveredNode;
            }

            draw_list->AddRect(hoveredMin, hoveredMax, IM_COL32(255, 255, 255, 255), 2.0f, 0, 2.0f);

            std::string nameStr = ToUTF8(hoveredNode->name);
            std::string fullPath = ToUTF8(hoveredNode->GetFullPath());

            ImGui::BeginTooltip();
            ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "%s", nameStr.c_str());
            if (!fullPath.empty()) {
                ImGui::TextDisabled("%s", fullPath.c_str());
            }
            ImGui::Text("Size: %s", FormatSize(hoveredNode->size).c_str());
            if (hoveredNode->isFolder) {
                ImGui::TextDisabled("Double-click to open folder");
            }
            ImGui::EndTooltip();
        }
    }

private:
    struct WeightedItem {
        FileNode* node;
        double weight;
    };

    double ComputeWeight(DWORDLONG size) const {
        if (useLogScale) {
            return std::log(1.0 + static_cast<double>(size));
        }
        return static_cast<double>(size);
    }

    static double WorstAspectRatio(const std::vector<WeightedItem>& row, double rowSum, double sideLength, double areaScale) {
        if (row.empty() || sideLength <= 0.0 || rowSum <= 0.0) {
            return (std::numeric_limits<double>::max)();
        }
        double rowArea = rowSum * areaScale;
        double rowThickness = rowArea / sideLength;
        if (rowThickness <= 0.0) {
            return (std::numeric_limits<double>::max)();
        }

        double maxRatio = 0.0;
        for (const auto& item : row) {
            double itemArea = item.weight * areaScale;
            double itemLen = itemArea / rowThickness;
            if (itemLen <= 0.0) continue;
            double ratio = (std::max)(rowThickness / itemLen, itemLen / rowThickness);
            if (ratio > maxRatio) maxRatio = ratio;
        }
        return maxRatio;
    }

    static bool HasPositiveChildren(const FileNode* node) {
        if (!node || !node->isFolder) return false;
        for (const auto* child : node->children) {
            if (child->size > 0) return true;
        }
        return false;
    }

    void DrawNodeRect(ImDrawList* draw_list, FileNode* node, ImVec2 nMin, ImVec2 nMax, int depth) {
        float w = nMax.x - nMin.x;
        float h = nMax.y - nMin.y;
        if (w < 2.0f || h < 2.0f) return;

        bool isFolder = node->isFolder;
        ImU32 col = GetCategoryColor(node->category, isFolder);

        if (activeFilter != FileCategory::Folder) {
            if (!isFolder && node->category != activeFilter) {
                col = IM_COL32(30, 30, 35, 255);
            } else if (isFolder && !ContainsCategory(node, activeFilter, 0)) {
                col = IM_COL32(28, 28, 32, 220);
            }
        }

        ImVec2 innerMin(nMin.x + 1.0f, nMin.y + 1.0f);
        ImVec2 innerMax(nMax.x - 1.0f, nMax.y - 1.0f);
        if (innerMax.x <= innerMin.x || innerMax.y <= innerMin.y) return;

        draw_list->AddRectFilled(innerMin, innerMax, col, 2.0f);
        draw_list->AddRect(innerMin, innerMax, IM_COL32(20, 20, 25, 255), 2.0f);

        if (ImGui::IsMouseHoveringRect(innerMin, innerMax)) {
            hoveredNode = node;
            hoveredMin = innerMin;
            hoveredMax = innerMax;
        }

        if (node == selectedNode) {
            draw_list->AddRect(innerMin, innerMax, IM_COL32(255, 145, 0, 255), 2.0f, 0, 3.0f);
        }

        float innerW = innerMax.x - innerMin.x;
        float innerH = innerMax.y - innerMin.y;
        bool willDrawChildren = HasPositiveChildren(node) && depth < 4 && innerW > 36.0f && innerH > 40.0f;

        if (willDrawChildren) {
            // Single-line folder header strip so text never overlaps child rectangles
            if (innerW > 48.0f) {
                std::string header = ToUTF8(node->name) + " (" + FormatSize(node->size) + ")";
                ImVec2 headerClipMax(innerMax.x - 2.0f, innerMin.y + 20.0f);
                draw_list->PushClipRect(innerMin, headerClipMax, true);
                draw_list->AddText(ImVec2(innerMin.x + 5.0f, innerMin.y + 3.0f), IM_COL32(240, 240, 245, 235), header.c_str());
                draw_list->PopClipRect();
            }

            ImVec2 childP0(innerMin.x + 3.0f, innerMin.y + 22.0f);
            ImVec2 childP1(innerMax.x - 3.0f, innerMax.y - 3.0f);
            if (childP1.x - childP0.x > 6.0f && childP1.y - childP0.y > 6.0f) {
                DrawSquarified(draw_list, node->children, childP0, childP1, depth + 1);
            }
        } else if (innerW > 54.0f && innerH > 22.0f) {
            std::string nameStr = ToUTF8(node->name);
            ImVec2 textPos(innerMin.x + 5.0f, innerMin.y + 3.0f);

            draw_list->PushClipRect(innerMin, innerMax, true);
            draw_list->AddText(textPos, IM_COL32(255, 255, 255, 235), nameStr.c_str());
            if (innerH > 38.0f) {
                draw_list->AddText(ImVec2(textPos.x, textPos.y + 16.0f), IM_COL32(195, 195, 200, 215), FormatSize(node->size).c_str());
            }
            draw_list->PopClipRect();
        }
    }

    static bool ContainsCategory(const FileNode* folder, FileCategory cat, int depth) {
        if (!folder || depth > 8) return false;
        for (const auto* child : folder->children) {
            if (!child->isFolder && child->category == cat) return true;
            if (child->isFolder && ContainsCategory(child, cat, depth + 1)) return true;
        }
        return false;
    }

    void DrawSquarified(ImDrawList* draw_list, const std::vector<FileNode*>& nodes, ImVec2 p0, ImVec2 p1, int depth) {
        if (nodes.empty() || depth > 5) return;

        float width = p1.x - p0.x;
        float height = p1.y - p0.y;
        if (width < 4.0f || height < 4.0f) return;

        std::vector<WeightedItem> items;
        items.reserve(nodes.size());
        double totalWeight = 0.0;
        for (auto* node : nodes) {
            if (node->size > 0) {
                double w = ComputeWeight(node->size);
                if (w > 0.0) {
                    totalWeight += w;
                    items.push_back({node, w});
                }
            }
        }
        if (items.empty() || totalWeight <= 0.0) return;

        std::sort(items.begin(), items.end(), [](const WeightedItem& a, const WeightedItem& b) {
            return a.weight > b.weight;
        });

        double curX = p0.x;
        double curY = p0.y;
        double remW = width;
        double remH = height;

        size_t idx = 0;
        while (idx < items.size() && remW >= 2.0 && remH >= 2.0 && totalWeight > 0.0) {
            double areaScale = (remW * remH) / totalWeight;
            bool verticalStrip = (remW >= remH);
            double shortSide = verticalStrip ? remH : remW;

            std::vector<WeightedItem> row;
            double rowSum = 0.0;
            double bestWorst = (std::numeric_limits<double>::max)();

            while (idx < items.size()) {
                WeightedItem candidate = items[idx];
                row.push_back(candidate);
                double newSum = rowSum + candidate.weight;
                double newWorst = WorstAspectRatio(row, newSum, shortSide, areaScale);
                if (row.size() > 1 && newWorst > bestWorst) {
                    row.pop_back();
                    break;
                }
                rowSum = newSum;
                bestWorst = newWorst;
                ++idx;
            }

            if (row.empty() || rowSum <= 0.0) break;

            double rowArea = rowSum * areaScale;
            double stripThickness = rowArea / shortSide;
            if (stripThickness < 1.0) {
                break;
            }

            double offset = 0.0;
            for (size_t r = 0; r < row.size(); ++r) {
                double itemSpan = (r + 1 == row.size())
                    ? (shortSide - offset)
                    : (shortSide * (row[r].weight / rowSum));

                ImVec2 nMin, nMax;
                if (verticalStrip) {
                    nMin = ImVec2(static_cast<float>(curX), static_cast<float>(curY + offset));
                    nMax = ImVec2(static_cast<float>(curX + stripThickness), static_cast<float>(curY + offset + itemSpan));
                } else {
                    nMin = ImVec2(static_cast<float>(curX + offset), static_cast<float>(curY));
                    nMax = ImVec2(static_cast<float>(curX + offset + itemSpan), static_cast<float>(curY + stripThickness));
                }

                nMin.x = (std::max)(nMin.x, p0.x);
                nMin.y = (std::max)(nMin.y, p0.y);
                nMax.x = (std::min)(nMax.x, p1.x);
                nMax.y = (std::min)(nMax.y, p1.y);

                DrawNodeRect(draw_list, row[r].node, nMin, nMax, depth);
                offset += itemSpan;
            }

            if (verticalStrip) {
                curX += stripThickness;
                remW -= stripThickness;
            } else {
                curY += stripThickness;
                remH -= stripThickness;
            }
            totalWeight -= rowSum;
        }
    }
};
