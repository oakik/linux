# pissarro: mainline Linux for the Redmi Note 11 Pro+ 5G

This branch (`pissarro`) ports mainline Linux to the Xiaomi Redmi Note 11
Pro+ 5G (global), codename pissarro, MediaTek MT6877 (Dimensity 920). It
sits on top of a mainline release tag and is rebased onto newer releases,
so expect force-pushes.

> **AI use:** most commits on this branch were written by Claude
> (Anthropic's AI assistant), working under the direction of the branch
> owner, who tests them on the phone. Every such commit carries a
> `Co-Authored-By: Claude` trailer. Commits have no `Signed-off-by` yet:
> per Documentation/process/coding-assistants.rst an AI must not add one;
> the owner will review, sign off and disclose the AI help before
> anything is sent upstream.

Commits marked `DEBUG:` or "not for upstream" are bring-up aids.

Status: boots to a USB shell (SSH over USB networking) from slot B. Build
tooling, boot-image packing, notes and the bring-up log live in a
separate repository.

Prior work this builds on: Ac1d1x's pissarro-kernel bring-up and its
MT6877 clock driver (credited in the respective commits).
