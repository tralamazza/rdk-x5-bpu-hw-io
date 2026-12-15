#!/usr/bin/env python3
"""No sleeping call inside a spinlock-held region of the kernel module.

A spinlock disables preemption, and the irq variants disable local interrupts,
so inside a critical section an allocation whose flags may reclaim, a user copy
that may fault a page in, or an explicit sleep is illegal: with
CONFIG_DEBUG_ATOMIC_SLEEP the kernel prints "BUG: sleeping function called from
invalid context", and without it the thread sleeps holding the lock, which is a
deadlock the next time anything contends for it.

The board cannot catch this for itself. Its vendor kernel does have
DEBUG_ATOMIC_SLEEP, but the paths are only reached by a client that submits a
batch on a live ring, and nothing in this repo does that. So the check is
static: scan each source file and report any sleeping call between a lock
acquire and its release.

A line scanner on purpose - every critical section in this module is short and
inside one function. It is a floor, not a proof: it follows lexical order, so an
acquire released only on one branch counts until the first release it sees.

  python3 tests/atomic_context.py [file ...]      # default: src/*.c

exit 0 clean, 1 with a report.
"""

import re
import sys

# Taking the lock: after these, the caller may not sleep. A semaphore is not
# here: it is a sleepable lock, and down_trylock() in this module only drains
# posted completions (x5_hw_disable), so treating it as a critical section
# would invent one.
ACQUIRE = re.compile(
    r"\b(spin_lock(_irqsave|_irq|_bh)?|read_lock(_irqsave|_irq|_bh)?|"
    r"write_lock(_irqsave|_irq|_bh)?|rcu_read_lock)\s*\(")
# Giving it back.
RELEASE = re.compile(
    r"\b(spin_unlock(_irqrestore|_irq|_bh)?|read_unlock(_irqrestore|_irq|_bh)?|"
    r"write_unlock(_irqrestore|_irq|_bh)?|rcu_read_unlock|up)\s*\(")
# Calls that may sleep, and so may not appear while a spinlock is held.
SLEEPER = re.compile(
    r"\b(kmalloc\w*|kzalloc\w*|kvmalloc\w*|kvzalloc\w*|vmalloc\w*|vzalloc\w*|"
    r"memdup_user|memdup|kstrdup\w*|strdup_user|get_user_pages|"
    r"copy_from_user|copy_to_user|_copy_from_user|_copy_to_user|"
    r"get_user|unsafe_get_user|put_user|unsafe_put_user|"
    r"__get_user|__put_user|"
    r"kvfree|vfree|vunmap|mutex_lock\w*|down_interruptible|down_killable|down|"
    r"msleep\w*|msleep_interruptible|usleep_range\w*|schedule_timeout\w*|"
    r"schedule|cond_resched\w*|wait_for_completion\w*|"
    r"iommu_map|iommu_unmap|ion_iommu_map\w*|ion_iommu_unmap\w*|"
    r"dma_alloc\w*|dma_map\w*)\s*\(")


def strip_comments(text):
    """Blank out block and line comments so prose cannot match a call pattern."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        two = text[i:i + 2]
        if two == "/*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:end]))
            i = end
        elif two == "//":
            end = text.find("\n", i)
            end = n if end < 0 else end
            out.append(" " * (end - i))
            i = end
        elif text[i] in "\"'":
            quote = text[i]
            j = i + 1
            while j < n and text[j] != quote:
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(" " * (j - i))
            i = j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def check(path):
    with open(path, encoding="utf-8") as handle:
        lines = strip_comments(handle.read()).splitlines()

    findings = []
    depth = 0
    lock_line = 0
    for i, line in enumerate(lines, 1):
        if depth > 0:
            hit = SLEEPER.search(line)
            if hit:
                findings.append(
                    "%s:%d: %s with a lock held (acquired at :%d)"
                    % (path, i, hit.group(0)[:-1], lock_line))
        acq = len(ACQUIRE.findall(line))
        rel = len(RELEASE.findall(line))
        if acq:
            lock_line = i
        depth = max(0, depth + acq - rel)
    return findings


def main():
    args = sys.argv[1:]
    if not args:
        import glob
        args = sorted(glob.glob("src/*.c"))
    findings = []
    for path in args:
        findings += check(path)
    for line in findings:
        print(line)
    if findings:
        print("ATOMIC-CONTEXT: FAIL (%d sleeping call(s) under a spinlock)"
              % len(findings))
        return 1
    print("ATOMIC-CONTEXT: PASS (%d file(s), no sleeping call under a spinlock)"
          % len(args))
    return 0


if __name__ == "__main__":
    sys.exit(main())
