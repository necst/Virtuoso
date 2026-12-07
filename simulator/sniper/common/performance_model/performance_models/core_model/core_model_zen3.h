#ifndef CORE_MODEL_ZEN3_H
#define CORE_MODEL_ZEN3_H
#include "core_model.h"
#include "zen3_rules.h"
class DynamicMicroOpZen3 : public DynamicMicroOp {
public:
    Zen3::Spec spec;
    DynamicMicroOpZen3(const MicroOp*, const CoreModel*, ComponentPeriod);
    const char* getType() const override { return "zen3"; }
    static Zen3::Spec classify(const MicroOp*);
};
class CoreModelZen3 : public BaseCoreModel<DynamicMicroOpZen3> {
public:
    IntervalContention* createIntervalContentionModel(const Core*) const override;
    RobContention* createRobContentionModel(const Core*) const override;
    unsigned getInstructionLatency(const MicroOp* uop) const override { return DynamicMicroOpZen3::classify(uop).latency; }
    unsigned getAluLatency(const MicroOp* uop) const override { return DynamicMicroOpZen3::classify(uop).occupancy; }
    unsigned getBypassLatency(const DynamicMicroOp* uop) const override;
    unsigned getLongestLatency() const override { return 32; }
    unsigned getLongLatencyCutoff() const override { return 30; }
};
#endif
