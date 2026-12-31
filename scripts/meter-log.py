# Experiment only: writes what the meter is told, with the second and the line that tells it.
p='src/core/work_meter.hpp'; s=open(p,encoding='utf-8').read()
old='void run(std::size_t task, WorkTime step, WorkTime after);'
assert s.count(old)==1
s=s.replace(old,'void run(std::size_t task, WorkTime step, WorkTime after, int line = __builtin_LINE());')
open(p,'w',encoding='utf-8',newline='\n').write(s)
p='src/core/work_meter.cpp'; s=open(p,encoding='utf-8').read()
s=s.replace('#include <algorithm>\n','#include <algorithm>\n#include <cstdio>\n#include <cstdlib>\n#include <format>\n',1)
s=s.replace('void WorkMeter::run(std::size_t task, WorkTime step, WorkTime after)','void WorkMeter::run(std::size_t task, WorkTime step, WorkTime after, int line)',1)
s=s.replace('} // namespace\n','''void tell(const std::string& what) {
    static std::FILE* const out = std::getenv("PACKER_METER_LOG") ? std::fopen(std::getenv("PACKER_METER_LOG"), "w") : nullptr;
    static const auto began = WorkMeter::Clock::now();
    if (!out)
        return;
    std::fprintf(out, "%.2f %s", seconds_between(began, WorkMeter::Clock::now()), what.c_str());
    std::fputc(10, out);
    std::fflush(out);
}

} // namespace
''',1)
def at(sig,line):
    global s
    i=s.index(sig); j=s.index('std::lock_guard lock(m_);\n',i)+len('std::lock_guard lock(m_);\n')
    s=s[:j]+'    '+line+'\n'+s[j:]
at('void WorkMeter::reset(','tell(std::format("reset {}", threads));')
at('void WorkMeter::set_waiting(','tell(std::format("waiting {}", bytes));')
at('std::size_t WorkMeter::add(','tell(std::format("add {} {} {} {:.3f}", tasks_.size(), bytes, kind, expected));')
at('void WorkMeter::run(','tell(std::format("run {} {:.2f} {:.2f} {:.2f} {:.2f} L{}", task, step.clock, step.threads, after.clock, after.threads, line));')
at('void WorkMeter::set_later(','tell(std::format("later {} {:.3f} {:.3f}", task, seconds, longest));')
at('std::optional<double> WorkMeter::finish(','tell(std::format("finish {}", task));')
at('void WorkMeter::measured(','tell(std::format("measured {} {} {:.3f} {:.3f}", task, kind, expected, took));')
i=s.index('    return std::max(left.clock, left.threads / at_once)')
s=s[:i]+'''    static Clock::time_point said;
    if (at - said > std::chrono::seconds(1)) {
        said = at;
        tell(std::format("LEFT {:.1f} {:.1f} at_once {:.2f} done {:.1f} later {:.1f} known {} in {:.1f} other {}", left.clock, left.threads, at_once, done, later, known_bytes, known_work, other_bytes));
    }
'''+s[i:]
open(p,'w',encoding='utf-8',newline='\n').write(s)
