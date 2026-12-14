# QNX Global Hackathon: what our submission must satisfy

Source: official rules, https://qnx.devpost.com/rules (read 2026-12-14). The official rules page wins over this summary.

## Hard deadline
- Submission closes **Dec 15, 2026, 2:00 pm Eastern = Wed Dec 16, 03:00 Taipei (GMT+8)**.
- No changes after that.

## Must-haves (checklist)
- [ ] Working project that runs on **QNX 8.0** (any supported target, ours = Raspberry Pi 5), installs and runs consistently, and works as shown in the video.
- [ ] Newly created between Nov 2 and Dec 15, 2026 (ours: yes).
- [ ] **Public repo** on GitHub, GitLab or Bitbucket with all source, assets and instructions. It may be private while we build, but must be **public before submitting** and stay public through judging (Jan 15–29, 2027).
- [ ] **Open-source LICENSE file**, detected and shown in the repo's About section.
- [ ] Repo shows it **genuinely builds for / runs on QNX 8.0**: QNX makefiles / qcc, the IFS buildfile, QNX APIs. Naming QNX in the README is not enough.
- [ ] **Build and run instructions**: QNX version, target (Pi 5), toolchain (SDP 8.0, qcc, BSP build 738).
- [ ] Text description of features and functionality.
- [ ] **"Evidence of QNX use"** in the description: name the exact files, functions and output that show the QNX connection.
- [ ] **Demo video under 3 minutes**, showing it running on the real device, **public on YouTube**, with no copyrighted music or third-party trademarks without permission.
- [ ] Pick **one category**.
- [ ] Everything in English.
- [ ] Original work, owned by the entrant. Open-source parts must follow their licenses (e.g. if we port anything from the Linux rp1-pio driver, respect GPL).
- [ ] Hardware not widely available: Pi 5 + Pico are widely available, so fine.

## Categories (pick one)
- Robotics & Medical (timing / safety / reliability critical)
- **Automotive & Mobility** (software-defined vehicle): fits the cluster sleep/wake crash story.
- **Low-level Software** (BSP components or device drivers *built with the QNX Driver Development Kit*): fits the msix-rp1 fix + RP1 PIO driver (V2).
- **Developer Tooling & Host Tools**: Racetrack as a race-window profiler tool.
- Open-Source Contribution & Ports (needs a new repo, upstream URL, no fork).

To decide with the owner. Racetrack-as-a-tool fits **Developer Tooling**; the cluster story fits **Automotive**.

## Judging (equal weights, after a pass/fail viability stage)
1. **Technological implementation**: well built, effective use of QNX 8.0, real non-trivial engineering.
2. **Design**: a complete, coherent product experience, *not just a proof of concept*.
3. **Potential impact**: a credible, specific real problem in a QNX market, and why a real-time OS like QNX is the right foundation.
4. **Innovation & AI creativity**: creative, non-obvious use of QNX, genuine understanding of the problem space.

Ties are broken by criterion order (technological implementation first).

## Bonus prizes we can target
- **Best use of QNX-specific technologies ($3,500)**: native message passing, resource managers, microkernel architecture, startup/boot customization, real-time services, security policies.
  Our plan covers pulses/MsgReceive, `/dev/racetrack` resource manager, process isolation + slm restart, custom IFS/boot, priorities.
- Best codelab/tutorial ($3,500): a separate tutorial written during the period, e.g. "GPIO interrupts in user space on Pi 5 with QNX 8.0" (the msix-rp1 vector-0 fix). Cheap win if time allows.

A project can win 1 overall + 1 bonus + community choice.
