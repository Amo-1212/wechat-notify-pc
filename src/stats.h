// 仪表盘统计：累计/今日处理消息、成功率，落盘到 stats.ini。
#pragma once

#include <map>
#include <string>
#include <vector>

namespace wcn {

// 某一天的消息计数：收到（含被屏蔽/勿扰拦截）、成功处理（弹出通知）
struct DayCount {
    unsigned long long received = 0;  // 当天收到的所有新消息
    unsigned long long delivered = 0; // 当天成功弹出的通知
};
using DailyHistory = std::map<std::wstring, DayCount>; // key = YYYY-MM-DD，升序

struct StatsData {
    unsigned long long total = 0;         // 累计成功投递 = 「总处理消息」
    unsigned long long today = 0;         // 今日成功投递 = 「今日处理消息」（换日清零）
    unsigned long long attempts = 0;      // 累计收到消息 = 「总消息」（含被名单/勿扰/静音屏蔽不通知的）
    unsigned long long delivered = 0;     // 累计成功投递（与 total 同步，保留兼容旧字段）
    unsigned long long todayAttempts = 0; // 今日收到消息 = 「今日总消息」（换日清零）
    int success = 100;                    // 保留兼容，仪表盘已不显示成功率
    std::wstring day;                     // 上次记录的本地日期 YYYY-MM-DD
};

std::wstring StatsPath();
StatsData LoadStats();
void SaveStats(const StatsData& s);
// 成功弹出一条通知：累加 delivered/total/today，自动换日清零并写盘。
void RecordDelivery(StatsData& s, bool ok);
// 主线程抽取：把读取线程累计的「收到消息数」并入统计，换日清零并写盘。n=0 时仅做换日检查。
void SyncReceived(StatsData& s, unsigned long long n);
std::wstring TodayString();

// 每日历史：落盘到 history.ini（每行「YYYY-MM-DD=收到数,处理数」），只保留最近 120 天。
DailyHistory LoadDailyHistory();
void SaveDailyHistory(const DailyHistory& h);
// 供统计面板用：返回最近 days 天的计数（含没有数据的空白天，按日期升序）。
// kind 0 = 收到数（含屏蔽），1 = 成功处理数。
struct DailyPoint {
    std::wstring day;       // YYYY-MM-DD
    std::wstring label;     // 「12/16」短标签
    unsigned long long value = 0;
    unsigned long long received = 0;  // 当天收到数（含屏蔽）
    unsigned long long delivered = 0; // 当天成功处理数
};
std::vector<DailyPoint> RecentDays(int days, int kind);

// 按日期区间取数（闭区间 [fromDay, toDay]，格式 YYYY-MM-DD），每天含收到/处理两个值。
// 返回区间内每一天（含空白天），升序。用于日历单选/框选后的图表绘制。
std::vector<DailyPoint> RangePoints(const std::wstring& fromDay, const std::wstring& toDay);
// 工具：给日期字符串加减天数，返回 YYYY-MM-DD。delta 可为负。
std::wstring DateAdd(const std::wstring& day, int delta);
// 工具：某天所在周的周一（含当天），返回 YYYY-MM-DD。
std::wstring WeekStart(const std::wstring& day);
// 工具：某天所在月的月初/月末。
std::wstring MonthStart(const std::wstring& day);
std::wstring MonthEnd(const std::wstring& day);

} // namespace wcn
