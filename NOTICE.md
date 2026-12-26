# Notices

`WarriorWithin.nro` (the Switch build of this port, `reWW.nro` in the build folder) is built from the following software.

| Component | Licence | Source |
| --- | --- | --- |
| reSOT / reWW (FulGerNet): recompiled game runtime, Xbox runtime glue, options and game hooks | MIT (reSOT's own code) | https://github.com/FulGerNet/rePOP |
| xboxrecomp 0.13.1 (vendored in reSOT) | MIT | https://github.com/sp00nznet/xboxrecomp |
| APU and NV2A register files derived from xemu | LGPL-2.1-or-later | https://github.com/xemu-project/xemu |
| How the sound chip treats 3D voices (tap format of the direction filters, resampling curve, low-passes), measured on a console by raddad772 in xemu pull request 3105; the numbers are used, the code is our own | (facts) | https://github.com/xemu-project/xemu/pull/3105 |
| Switch host approach and small pieces from street2-nx (xsaja) | GPL-3.0 | https://github.com/xsaja/street2-nx |
| Performance ideas from brextreme-nx (xsaja); studied as a reference, no code used | (none used) | https://github.com/xsaja/brextreme-nx |
| PGO collection and merge tools (pgo_switch.c, pgo_merge.py) and the LTO setup, adapted from renut_nx_ultimate_base (ChanseyIsTheBest; banjo_pgo.cpp from sa2-nx; method from nfsmw-nx by StevensND) | GPL-3.0 | https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base |
| The program's code and data on 2 MB memory pages (port/switch/src/code_blocks_switch.cpp), from renut_nx_ultimate_base (ChanseyIsTheBest; written for kameo-nx after the Torchlight port's idea, the data part by ssasr-nx) | GPL-3.0 | https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base |
| libnx, deko3d | ISC / zlib | https://github.com/switchbrew/libnx, https://github.com/devkitPro/deko3d |
| uam (as vendored in street2-nx) | GPL-3.0 | https://github.com/devkitPro/uam |
| zlib (boot splash) | zlib | https://zlib.net |
| SPIRV-Cross | Apache-2.0 | https://github.com/KhronosGroup/SPIRV-Cross |
| glslang | BSD-3-Clause and others | https://github.com/KhronosGroup/glslang |
| SDL3 headers | zlib | https://github.com/libsdl-org/SDL |
| extract-xiso (used to read the user's own disc image; not included) | see its repository | https://github.com/XboxDev/extract-xiso |

The Switch port's own code is licensed under the GNU General Public License version 3 (`LICENSE`);
the full text of every licence above is in `LICENSES.txt`.

The code lifted from the game by reSOT stays derived from the original game and is not covered by
any of these licences.

Prince of Persia: Warrior Within is © Ubisoft Entertainment. Nintendo Switch is a trademark of
Nintendo. This project is not affiliated with or endorsed by Ubisoft, Nintendo or the reSOT authors.
No game files are included.
