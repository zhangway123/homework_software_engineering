#pragma once

// 综合排序权重（REQ-011“权重为可配置项”）。
// 读取时若数据损坏（负数 / 全为 0 / 和不是 1），回退到默认 0.5/0.2/0.1/0.2。
struct ScoreConfig {
    double matchWeight = 0.5;
    double ratingWeight = 0.2;
    double viewWeight = 0.1;
    double salesWeight = 0.2;
};
