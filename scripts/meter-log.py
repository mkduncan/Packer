# Experiment only: writes what the meter is told, with the second and the line that tells it.
p='src/core/work_meter.hpp'; s=open(p,encoding='utf-8').read()
old='void run(std::size_t task, double step, double after);'
assert s.count(old)==1
s=s.replace(old,'void run(std::size_t task, double step, double after, int line = __builtin_LINE());')
open(p,'w',encoding='utf-8',newline='\n').write(s)
p='src/core/work_meter.cpp'; s=open(p,encoding='utf-8').read()
s=s.replace('#include <algorithm>\n','#include <algorithm>\n#include <cstdio>\n#include <cstdlib>\n',1)
s=s.replace('void WorkMeter::run(std::size_t task, double step, double after)','void WorkMeter::run(std::size_t task, double step, double after, int line)',1)
s=s.replace('} // namespace\n','''template <class... A> void tell(const char* f, A... a) {
    static std::FILE* const out = std::getenv("PACKER_METER_LOG") ? std::fopen(std::getenv("PACKER_METER_LOG"), "w") : nullptr;
    static const auto began = WorkMeter::Clock::now();
    if (!out)
        return;
    std::fprintf(out, "%.2f ", seconds_between(began, WorkMeter::Clock::now()));
    std::fprintf(out, f, a...);
    std::fputc(10, out);
    std::fflush(out);
}

} // namespace
''',1)
def at(sig,line):
    global s
    i=s.index(sig); j=s.index('std::lock_guard lock(m_);\n',i)+len('std::lock_guard lock(m_);\n')
    s=s[:j]+'    '+line+'\n'+s[j:]
at('void WorkMeter::reset(','tell("reset %u", threads);')
at('void WorkMeter::set_waiting(','tell("waiting %llu", static_cast<unsigned long long>(bytes));')
at('std::size_t WorkMeter::add(','tell("add %zu %llu %s %.3f", tasks_.size(), static_cast<unsigned long long>(bytes), kind.c_str(), expected);')
at('void WorkMeter::run(','tell("run %zu %.3f %.3f L%d", task, step, after, line);')
at('void WorkMeter::set_later(','tell("later %zu %.3f %.3f", task, seconds, longest);')
at('std::optional<double> WorkMeter::finish(','tell("finish %zu", task);')
at('void WorkMeter::measured(','tell("measured %s %.4f %.4f", kind.c_str(), expected, took);')
old='    return std::max(longest, left / threads_) + std::max(later_longest, later / threads_);\n'
assert s.count(old)==1
s=s.replace(old,'''    static Clock::time_point said;
    if (at - said > std::chrono::seconds(1)) {
        said = at;
        tell("LEFT %.1f/%u longest %.1f later %.1f longest %.1f known %.0f in %.1f other %.0f", left, threads_, longest, later, later_longest, known_bytes, known_seconds, other_bytes);
    }
'''+old)
open(p,'w',encoding='utf-8',newline='\n').write(s)

# The processor time of each job beside its wall time: threads that share a core take longer than their work.
p='src/engine/optimizer.cpp'; s=open(p,encoding='utf-8').read()
s=s.replace('#include <algorithm>\n','#include <algorithm>\n#include <ctime>\n',1)
i=s.index('std::string kind_of(const Trial& t) {')
s=s[:i]+'''double cpu_now() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
}

'''+s[i:]
old='''        const auto began = Clock::now();
        auto enc = encode_block(sample, stage_specs(t), ctx_for(t));
'''
assert s.count(old)==1
s=s.replace(old,'        const double cpu = cpu_now();\n'+old)
old='''        if (meter && enc)
            meter->measured("pack " + kind_of(t), t.r.encode_seconds * sample_share, t.sample_took);
'''
assert s.count(old)==1
s=s.replace(old,old+'''        if (meter && enc)
            meter->note(std::format("sample of {} {} {}: wall {:.3f} cpu {:.3f} modeled {:.3f} share {:.4f}", hint.task, hint.lane, t.r.method, t.sample_took, cpu_now() - cpu, t.r.encode_seconds * sample_share, sample_share));
''')
old='''            const auto began = Clock::now();
            auto r = encode_block(raw, specs, bc);
'''
assert s.count(old)==1
s=s.replace(old,'            const double cpu = cpu_now();\n'+old)
s=s.replace('auto pack_whole = [&raw, meter](','auto pack_whole = [&raw, &hint, meter](',1)
old='''                meter->measured(kind, expected, seconds_since(began));
'''
assert s.count(old)==1
s=s.replace(old,old.replace('                meter','            {\n                meter')+'''                meter->note(std::format("whole of {} {} {}: wall {:.3f} cpu {:.3f} expected {:.3f} raw {}", hint.task, hint.lane, kind, seconds_since(began), cpu_now() - cpu, expected, raw.size()));
            }
''')
open(p,'w',encoding='utf-8',newline='\n').write(s)
p='src/core/work_meter.hpp'; s=open(p,encoding='utf-8').read()
s=s.replace('    void set_waiting(','    void note(const std::string& what);\n    void set_waiting(',1)
open(p,'w',encoding='utf-8',newline='\n').write(s)
p='src/core/work_meter.cpp'; s=open(p,encoding='utf-8').read()
s=s.replace('void WorkMeter::set_waiting(','void WorkMeter::note(const std::string& what) {\n    std::lock_guard lock(m_);\n    tell("%s", what.c_str());\n}\n\nvoid WorkMeter::set_waiting(',1)
open(p,'w',encoding='utf-8',newline='\n').write(s)
