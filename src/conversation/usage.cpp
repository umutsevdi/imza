#include "conversation/persistence.h"

#include "common/util.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace imza {

namespace {

    using ModelKey    = std::pair<std::string, std::string>;
    using ModelBucket = std::map<ModelKey, UsageModelRow>;

    void add_model_row(ModelBucket& bucket, const std::string& provider,
        const std::string& model, std::uint64_t prompt,
        std::uint64_t completion, std::uint64_t total, double cost)
    {
        auto& agg    = bucket[{ provider, model }];
        agg.provider = provider;
        agg.model    = model;
        agg.prompt += prompt;
        agg.completion += completion;
        agg.total += total;
        agg.cost += cost;
    }

    void flush_day_models(std::map<std::string, UsageDayRow>& by_day,
        std::map<std::string, ModelBucket>& day_models,
        std::vector<UsageDayRow>& out)
    {
        out.reserve(by_day.size());
        for (auto& [day, row] : by_day) {
            auto& rows = day_models[day];
            row.by_model.reserve(rows.size());
            for (auto& [key, model] : rows) {
                row.by_model.push_back(std::move(model));
            }
            out.push_back(std::move(row));
        }
    }

    bool usage_entry_day(const UsageEntry& entry, std::string& day)
    {
        if (entry.finished_at == std::chrono::system_clock::time_point { }) {
            return false;
        }
        day = format_local_time(entry.finished_at, "%Y-%m-%d");
        return true;
    }

} // namespace

std::vector<UsageBreakdownRow> rollup_usage_by_model(
    const std::vector<UsageEntry>& entries)
{
    ModelBucket rows;
    for (const UsageEntry& entry : entries) {
        add_model_row(rows, entry.provider, entry.model, entry.usage.prompt,
            entry.usage.completion, entry.usage.total, entry.cost);
    }
    std::vector<UsageBreakdownRow> out;
    out.reserve(rows.size());
    for (auto& [key, row] : rows) {
        out.push_back(std::move(row));
    }
    return out;
}

GlobalUsageSummary summarize_usage(
    const std::vector<UsageEntry>& entries, std::string fallback_day)
{
    GlobalUsageSummary out;
    std::map<std::string, UsageDayRow> by_day;
    std::map<std::string, ModelBucket> day_models;
    for (const UsageEntry& entry : entries) {
        out.prompt += entry.usage.prompt;
        out.completion += entry.usage.completion;
        out.total += entry.usage.total;
        out.total_cost += entry.cost;
        std::string day = fallback_day;
        usage_entry_day(entry, day);
        UsageDayRow& row = by_day[day];
        row.day          = day;
        row.total += entry.usage.total;
        row.cost += entry.cost;
        add_model_row(day_models[day], entry.provider, entry.model, 0, 0,
            entry.usage.total, entry.cost);
    }
    out.by_model = rollup_usage_by_model(entries);
    flush_day_models(by_day, day_models, out.by_day);
    return out;
}

GlobalUsageSummary summarize_saved_usage(
    const std::vector<SavedSession>& saved)
{
    GlobalUsageSummary out;
    std::map<std::string, UsageDayRow> by_day;
    std::map<std::string, ModelBucket> day_models;
    ModelBucket by_model;
    for (const SavedSession& session : saved) {
        out.prompt += session.usage.prompt;
        out.completion += session.usage.completion;
        out.total += session.usage.total;
        out.total_cost += session.usage.cost;
        for (const UsageModelRow& row : session.usage.by_model) {
            add_model_row(by_model, row.provider, row.model, row.prompt,
                row.completion, row.total, row.cost);
        }
        const std::string fallback_day
            = session.saved_at.size() >= 10 ? session.saved_at.substr(0, 10)
                                            : "";
        if (!session.usage.by_day.empty()) {
            for (const UsageDayRow& row : session.usage.by_day) {
                // Legacy entries predating per-request timestamps were once
                // bucketed at epoch; remap that poison bucket to save day.
                const std::string day
                    = row.day == "1970-01-01" && !fallback_day.empty()
                    ? fallback_day
                    : row.day;
                auto& agg = by_day[day];
                agg.day   = day;
                agg.total += row.total;
                agg.cost += row.cost;
                for (const UsageModelRow& model : row.by_model) {
                    add_model_row(day_models[day], model.provider, model.model,
                        model.prompt, model.completion, model.total,
                        model.cost);
                }
            }
        } else if (!fallback_day.empty()
            && (session.usage.total > 0 || session.usage.cost > 0.0)) {
            auto& agg = by_day[fallback_day];
            agg.day   = fallback_day;
            agg.total += session.usage.total;
            agg.cost += session.usage.cost;
            for (const UsageModelRow& model : session.usage.by_model) {
                add_model_row(day_models[fallback_day], model.provider,
                    model.model, model.prompt, model.completion, model.total,
                    model.cost);
            }
        }
    }
    out.by_model.reserve(by_model.size());
    for (auto& [key, row] : by_model) {
        out.by_model.push_back(std::move(row));
    }
    flush_day_models(by_day, day_models, out.by_day);
    return out;
}

GlobalUsageSummary global_usage_summary()
{
    return summarize_saved_usage(saved_sessions());
}

} // namespace imza
