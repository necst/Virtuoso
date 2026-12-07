#include "core_model_zen3.h"
#include "rob_contention.h"
#include "core.h"
#include "stats.h"
#include "log.h"
#include "simulator.h"
#include "config.hpp"
#include <array>
extern "C" {
#include <xed-iclass-enum.h>
}
namespace {
struct Tables {
    std::array<Zen3::Spec,XED_ICLASS_LAST> narrow,wide;
    Tables() {
        for(unsigned i=0;i<XED_ICLASS_LAST;++i) {
            auto name=xed_iclass_enum_t2str(static_cast<xed_iclass_enum_t>(i));
            narrow[i]=Zen3::classify(name,32);wide[i]=Zen3::classify(name,64);
        }
    }
};
class RobContentionZen3 : public RobContention {
    Zen3::Resources resources;
    ComponentTime now;
    std::array<SubsecondTime,Zen3::DividerCount> busy;
    UInt64 issued=0,fallback=0,blocked=0,loads=0,stores=0;
public:
    explicit RobContentionZen3(const Core* core):now(core->getDvfsDomain()) {
        busy.fill(SubsecondTime::Zero());
        registerStatsMetric("zen3",core->getId(),"issued_uops",&issued);
        registerStatsMetric("zen3",core->getId(),"fallback_uops",&fallback);
        registerStatsMetric("zen3",core->getId(),"blocked_issue_attempts",&blocked);
        registerStatsMetric("zen3",core->getId(),"load_uops",&loads);
        registerStatsMetric("zen3",core->getId(),"store_uops",&stores);
    }
    void initCycle(SubsecondTime t) override {now.setElapsedTime(t);resources.reset();}
    bool tryIssue(const DynamicMicroOp& uop) override {
        auto s=uop.getCoreSpecificInfo<DynamicMicroOpZen3>()->spec;
        bool ok=resources.reserve(s,s.divider==Zen3::None || busy[s.divider]<=now);
        if(!ok)++blocked;
        return ok;
    }
    void doIssue(DynamicMicroOp& uop) override {
        auto s=uop.getCoreSpecificInfo<DynamicMicroOpZen3>()->spec;
        ++issued;if(s.fallback)++fallback;
        if(s.kind==Zen3::Load)++loads;
        if(s.kind==Zen3::Store)++stores;
        if(s.divider!=Zen3::None)busy[s.divider]=now+s.occupancy;
    }
};
}
Zen3::Spec DynamicMicroOpZen3::classify(const MicroOp* uop) {
    if(uop->isLoad() || uop->isStore()) return Zen3::memory(uop->isLoad()?Zen3::Load:Zen3::Store,uop->getMemoryAccessSize(),uop->isFpLoadStore());
    if(uop->isBranch()) {Zen3::Spec s;s.ports=Zen3::BRU|Zen3::ALU0;return s;}
    static const Tables table;
    auto opcode=uop->getInstructionOpcode();
    LOG_ASSERT_ERROR(opcode>=0 && opcode<XED_ICLASS_LAST,"Invalid Zen3 opcode %d",opcode);
    return uop->getOperandSize()>32?table.wide[opcode]:table.narrow[opcode];
}
DynamicMicroOpZen3::DynamicMicroOpZen3(const MicroOp* uop,const CoreModel* model,ComponentPeriod period)
    :DynamicMicroOp(uop,model,period),spec(classify(uop)) {}
unsigned CoreModelZen3::getBypassLatency(const DynamicMicroOp* uop) const {
    // Cache model supplies the four-cycle L1 integer load latency. FP load
    // result forwarding adds three cycles; never charge execute-op latency on loads.
    return uop->getMicroOp()->isLoad() && uop->getMicroOp()->isFpLoadStore()?3:0;
}
IntervalContention* CoreModelZen3::createIntervalContentionModel(const Core*) const {
    LOG_PRINT_ERROR("Zen3 requires perf_model/core/type=rob; interval mode is unsupported");return nullptr;
}
RobContention* CoreModelZen3::createRobContentionModel(const Core* core) const {
    LOG_ASSERT_ERROR(Sim()->getCfg()->getIntArray("perf_model/core/logical_cpus",core->getId())==1,"Zen3 currently supports SMT disabled only");
    return new RobContentionZen3(core);
}
