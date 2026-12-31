import re
p='src/core/work_meter.cpp'; s=open(p,encoding='utf-8').read()
s=s.replace('#include <algorithm>\n','#include <algorithm>\n#include <cstdio>\n#include <cstdlib>\n',1)
s=s.replace('} // namespace\n','''// Experiment only: what the meter is told, with the second.
template <class... A> void tell(const char* f, A... a) {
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
at('void WorkMeter::run(','tell("run %zu %.3f %.3f", task, step, after);')
at('void WorkMeter::set_later(','tell("later %zu %.3f %.3f", task, seconds, longest);')
at('std::optional<double> WorkMeter::finish(','tell("finish %zu", task);')
at('void WorkMeter::measured(','tell("measured %s %.4f %.4f", kind.c_str(), expected, took);')
open(p,'w',encoding='utf-8',newline='\n').write(s)
