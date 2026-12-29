# Third-party licences

What the container image ships beside mxl-decklink itself (MIT, `LICENSE`). Written by
`docker/licenses.sh` while the image is built; each image has its own list in
`/usr/share/doc/mxl-decklink/THIRD_PARTY_LICENSES.md`, and the texts beside it in `/usr/share/doc/`.

## Built from source

| Component | Version | Licence | Source | Texts in `/usr/share/doc/` |
| --- | --- | --- | --- | --- |
| DeckLink SDK headers | 12.2.2 | Blackmagic Design licence in the headers | https://www.blackmagicdesign.com/developer/ | `decklink-sdk` |
| MXL | 218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7 | Apache-2.0 | https://github.com/dmf-mxl/mxl | `mxl` |
| fmt (in MXL) | 12.2.1 | MIT | https://github.com/fmtlib/fmt | `fmt` |
| spdlog (in MXL) | 1.17.0 | MIT | https://github.com/gabime/spdlog | `spdlog` |
| stduuid (in MXL) | 1.2.3 | MIT | https://github.com/mariusbancila/stduuid | `stduuid` |
| Microsoft GSL (in MXL) | 4.2.2 | MIT | https://github.com/microsoft/GSL | `ms-gsl` |
| libuuid (in MXL) | 1.0.3 | BSD-3-Clause | https://sourceforge.net/projects/libuuid/ | `libuuid` |
| picojson (in MXL and in mxl-decklink) | 1.3.0 | BSD-2-Clause | https://github.com/kazuho/picojson | `picojson` |
| nmos-cpp, with the AMWA NMOS JSON schemas | fe303849527394b03bdedc8f161f377fe458bb62 | Apache-2.0 | https://github.com/sony/nmos-cpp | `nmos-cpp` |
| jwt-cpp (in nmos-cpp) | as in nmos-cpp | MIT | https://github.com/Thalhammer/jwt-cpp | `jwt-cpp` |
| JSON schema validator (in nmos-cpp) | as in nmos-cpp | MIT | https://github.com/pboettch/json-schema-validator | `json-schema-validator` |
| JSON for Modern C++ (in nmos-cpp) | 3.11.3-1 | MIT | https://github.com/nlohmann/json | `nlohmann-json` |
| WebSocket++ (in nmos-cpp) | 0.8.2-4 | BSD-3-Clause | https://github.com/zaphoyd/websocketpp | `websocketpp` |
| Boost headers (in nmos-cpp) | 1.83.0-2.1ubuntu3.2 | BSL-1.0 | https://www.boost.org | `boost` |
| Vue (in the web UI) | 3.5.40 | MIT | https://github.com/vuejs/core | `vue` |
| mxl-decklink | 1.0.8 | MIT | https://github.com/LeeO86/mxl-decklink | `mxl-decklink` |

## Ubuntu packages

The licence texts are in `/usr/share/doc/<package>/copyright`, the sources on https://packages.ubuntu.com.

| Package | Version | Source package | Licences named in its copyright file |
| --- | --- | --- | --- |
| apt | 2.8.3 | apt | BSD-3-clause; Expat; GPL-2; GPL-2+ |
| base-files | 13ubuntu10.4 | base-files | see the file |
| base-passwd | 3.6.3build1 | base-passwd | GPL-2; public-domain |
| bash | 5.2.21-2ubuntu4 | bash | BSD-4-clause-UC; BSD-4-clause-UC and MIT-like; GFDL-NIV-1.3; GPL-2+; GPL-3+; GPL-3+ with Bison exception; Latex2e; MIT-like; permissive |
| bsdutils | 1:2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| ca-certificates | 20260601~24.04.1 | ca-certificates | GPL-2+; MPL-2.0 |
| coreutils | 9.4-3ubuntu6.2 | coreutils | BSD-4-clause-UC; FSFULLR; GFDL-NIV-1.3; GPL-3+; GPL-3+ and BSD-4-clause-UC; GPL-3+ and ISC; ISC |
| curl | 8.5.0-2ubuntu10.11 | curl | BSD-3-Clause; BSD-3-clause; BSD-4-Clause-UC; FSFULLR; GPL-2+ with Autoconf-data exception; GPL-2+ with Libtool exception; GPL-3+ with Autoconf-data exception; ISC; OLDAP-2.8; X11; curl |
| dash | 0.5.12-6ubuntu5 | dash | BSD-3-Clause; BSD-3-clause; GPL-2+; public-domain |
| debconf | 1.5.86ubuntu1 | debconf | BSD-2-clause |
| debianutils | 5.17build1 | debianutils | GPL-2+; SMAIL-GPL; public-domain |
| diffutils | 1:3.10-1build1 | diffutils | FSFAP; FSFULLR; GFDL-NIV-1.3; GPL-2+; GPL-3+; GPL-3+ and FSFULLR; GPL-3+ with autoconf exception; GPL-3+ with texinfo exception; LGPL-2.0+; LGPL-2.1+; LGPL-3.0+; LGPL-3.0+ or GPL-2+; X11; public-domain |
| dpkg | 1.22.6ubuntu6.6 | dpkg | GPL-2+; public-domain-s-s-d |
| e2fsprogs | 1.47.0-2.4~exp1ubuntu4.1 | e2fsprogs | Apache-2; BSD-3-Clause; GPL or MIT-US-export; GPL-2; GPL-2+ with Texinfo exception; ISC; Kazlib; LGPL-2; Latex2e |
| findutils | 4.9.0-5build1 | findutils | BSD-3-clause; BSD-3-clause and/or GPL-3+; FSFAP; FSFULLR; GFDL-NIV-1.3+; GPL with automake exception; GPL-2+; GPL-2+ with Autoconf-data exception; GPL-3+; GPL-3+ with Autoconf-data exception; GPL-3+ with Bison-2.2 exception; ISC; ISC and/or LGPL-2.1+; LGPL-2+; LGPL-2.1+; LGPL-3; LGPL-3+; X11; public-domain |
| gcc-14-base | 14.2.0-4ubuntu2~24.04.1 | gcc-14 | see the file |
| gpgv | 2.4.4-2ubuntu17.4 | gnupg2 | BSD-3-clause; CC0-1.0; Expat; GPL-2+; GPL-3+; GPL-3+ or BSD-3-clause; LGPL-2.1+; LGPL-3+; LGPL-3+ or GPL-2+; RFC-Reference; TinySCHEME; permissive |
| grep | 3.11-4build1 | grep | GPL-3+ |
| gzip | 1.12-1ubuntu3.1 | gzip | FSF-manpages; GFDL-1.3+-no-invariant; GPL-3+ |
| hostname | 3.23+nmu2ubuntu2 | hostname | GPL-2 |
| init-system-helpers | 1.66ubuntu1 | init-system-helpers | BSD-3-clause; GPL-2+ |
| libacl1 | 2.3.2-1build1.1 | acl | GPL-2+; LGPL-2+ |
| libapt-pkg6.0t64 | 2.8.3 | apt | BSD-3-clause; Expat; GPL-2; GPL-2+ |
| libassuan0 | 2.5.6-1build1 | libassuan | GAP; GAP~FSF; GPL-2+; GPL-2+ with libtool exception; GPL-3+; LGPL-2.1+; LGPL-3+ |
| libattr1 | 1:2.5.2-1build1.1 | attr | GPL-2+; LGPL-2+ |
| libaudit-common | 1:3.1.2-2.1build1.1 | audit | GPL-2; LGPL-2.1 |
| libaudit1 | 1:3.1.2-2.1build1.1 | audit | GPL-2; LGPL-2.1 |
| libblkid1 | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| libbrotli1 | 1.1.0-2build2 | brotli | MIT |
| libbz2-1.0 | 1.0.8-5.1build0.1 | bzip2 | BSD-variant; GPL-2 |
| libc-bin | 2.39-0ubuntu8.7 | glibc | see the file |
| libc6 | 2.39-0ubuntu8.7 | glibc | see the file |
| libcap-ng0 | 0.8.4-2build2 | libcap-ng | GPL-2+; GPL-3; LGPL-2.1+ |
| libcap2 | 1:2.66-5ubuntu2.4 | libcap2 | BSD-3-clause; BSD-3-clause or GPL-2; BSD-3-clause or GPL-2+; GPL-2; GPL-2+ |
| libcom-err2 | 1.47.0-2.4~exp1ubuntu4.1 | e2fsprogs | Apache-2; BSD-3-Clause; GPL or MIT-US-export; GPL-2; GPL-2+ with Texinfo exception; ISC; Kazlib; LGPL-2; Latex2e |
| libcrypt1 | 1:4.4.36-4build1 | libxcrypt | see the file |
| libcurl4t64 | 8.5.0-2ubuntu10.11 | curl | BSD-3-Clause; BSD-3-clause; BSD-4-Clause-UC; FSFULLR; GPL-2+ with Autoconf-data exception; GPL-2+ with Libtool exception; GPL-3+ with Autoconf-data exception; ISC; OLDAP-2.8; X11; curl |
| libdb5.3t64 | 5.3.28+dfsg2-7 | db5.3 | Artistic or BSD-3-clause; BSD-3-clause; BSD-3-clause-fjord; GPL; GPL or Artistic; GPL-3; MIT-old; Ms-PL; Sleepycat; Sleepycat and BSD-3-clause; TCL-like; X11; zlib |
| libdebconfclient0 | 0.271ubuntu3 | cdebconf | BSD-2-Clause; BSD-2-clause; GPL-2+ |
| libext2fs2t64 | 1.47.0-2.4~exp1ubuntu4.1 | e2fsprogs | Apache-2; BSD-3-Clause; GPL or MIT-US-export; GPL-2; GPL-2+ with Texinfo exception; ISC; Kazlib; LGPL-2; Latex2e |
| libffi8 | 3.4.6-1build1 | libffi | Expat; GPL; GPL-2+; GPL-3+; MPL-1.1 or GPL-2+ or LGPL-2.1+; X11; public-domain |
| libgcc-s1 | 14.2.0-4ubuntu2~24.04.1 | gcc-14 | see the file |
| libgcrypt20 | 1.10.3-2ubuntu0.1 | libgcrypt20 | see the file |
| libgmp10 | 2:6.3.0+dfsg-2ubuntu6.1 | gmp | GPL-2+; GPL-2+ or LGPL-3+; GPL-3+; GPL-3+ with Bison exception; LGPL-3+ |
| libgnutls30t64 | 3.8.3-1.1ubuntu3.6 | gnutls28 | Apache-2.0; BSD-3-Clause; CC0 license; Expat; GPLv3+; LGPLv2.1+; LGPLv3+_or_GPLv2+; The main library is licensed under GNU Lesser |
| libgpg-error0 | 1.47-3build2.1 | libgpg-error | BSD-3-clause; GPL-3+; LGPL-2.1+; LGPL-2.1+ or BSD-3-clause; g10-permissive |
| libgssapi-krb5-2 | 1.20.1-6ubuntu2.7 | krb5 | see the file |
| libhogweed6t64 | 3.9.1-2.2build1.1 | nettle | Expat; GAP; GPL-2; GPL-2+; GPL-3+ with Autoconf exception; LGPL-2+; LGPL-3+; LGPL-3+ or GPL-2+; public-domain |
| libidn2-0 | 2.3.7-2build1.1 | libidn2 | GPL-2+; GPL-3+; LGPL-3+; LGPL-3+ or GPL-2+; Unicode |
| libk5crypto3 | 1.20.1-6ubuntu2.7 | krb5 | see the file |
| libkeyutils1 | 1.6.3-3build1 | keyutils | GPL-2+; LGPL-2+ |
| libkrb5-3 | 1.20.1-6ubuntu2.7 | krb5 | see the file |
| libkrb5support0 | 1.20.1-6ubuntu2.7 | krb5 | see the file |
| libldap2 | 2.6.10+dfsg-0ubuntu0.24.04.1 | openldap | BSD-3-clause; BSD-3-clause-California; BSD-3-clause-variant; BSD-4-clause-California; Beerware; Expat; Expat-ISC; Expat-UNM; F5; FSF-unlimited; FSF-unlimited and GPL-2+ with Autoconf exception; FSF-unlimited and GPL-2+ with Libtool exception; FSF-unlimited and OpenLDAP-2.8; GPL-2+; GPL-2+ with Autoconf exception; GPL-2+ with Libtool exception; GPL-2+ with Libtool exception and GPL-3+ with Libtool exception and GPL-3+; GPL-3+; GPL-3+ with Autoconf exception; GPL-3+ with Libtool exception; JCG; MIT-XC; NeoSoft-permissive; OpenLDAP-2.8; OpenLDAP-2.8 and BSD-3-clause; OpenLDAP-2.8 and BSD-3-clause-variant; OpenLDAP-2.8 and BSD-4-clause-California; OpenLDAP-2.8 and Beerware; OpenLDAP-2.8 and Expat; OpenLDAP-2.8 and Expat-ISC; OpenLDAP-2.8 and Expat-UNM; OpenLDAP-2.8 and FSF-unlimited and GPL-2+ with Libtool exception; OpenLDAP-2.8 and JCG and UMich; OpenLDAP-2.8 and UMich; OpenLDAP-2.8 and UMich and F5; UMich; public-domain |
| liblz4-1 | 1.9.4-1build1.1 | lz4 | BSD-2-clause; GPL-2+; GPL-2+ or BSD-2-clause |
| liblzma5 | 5.6.1+really5.4.5-1ubuntu0.3 | xz-utils | Autoconf; GPL-2; GPL-2+; LGPL-2.1+; PD; PD-debian; config-h; noderivs; none; permissive-fsf; permissive-nowarranty; probably-PD |
| libmd0 | 1.1.0-2build1.1 | libmd | BSD-2-clause; BSD-2-clause-NetBSD; BSD-3-clause; BSD-3-clause-Aaron-D-Gifford; Beerware; ISC; public-domain-md4; public-domain-md5; public-domain-sha1 |
| libmount1 | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| libncursesw6 | 6.4+20240113-1ubuntu2 | ncurses | BSD-3-clause; MIT/X11; X11 |
| libnettle8t64 | 3.9.1-2.2build1.1 | nettle | Expat; GAP; GPL-2; GPL-2+; GPL-3+ with Autoconf exception; LGPL-2+; LGPL-3+; LGPL-3+ or GPL-2+; public-domain |
| libnghttp2-14 | 1.59.0-1ubuntu0.4 | nghttp2 | BSD-2-clause; Expat; GPL-3+ with autoconf exception; MIT; all-permissive |
| libnpth0t64 | 1.6-3.1build1 | npth | LGPL-2.1+ |
| libp11-kit0 | 0.25.3-4ubuntu2.1 | p11-kit | Apache-2.0; BSD-3-clause; FSFAP; FSFULLR; GPL-2+ with Autoconf-data exception; GPL-3+ with Autoconf-data exception; ISC; LGPL-2.1+; X11; customFSFUL; customFSFULLRWD |
| libpam-modules | 1.5.3-5ubuntu5.5 | pam | BSD-3-clause or GPL; BSD-tcp_wrappers; Beerware; GPL-2; GPL-2+; GPL-3; GPL-3+ with Bison exception; LGPL-2+; public-domain |
| libpam-modules-bin | 1.5.3-5ubuntu5.5 | pam | BSD-3-clause or GPL; BSD-tcp_wrappers; Beerware; GPL-2; GPL-2+; GPL-3; GPL-3+ with Bison exception; LGPL-2+; public-domain |
| libpam-runtime | 1.5.3-5ubuntu5.5 | pam | BSD-3-clause or GPL; BSD-tcp_wrappers; Beerware; GPL-2; GPL-2+; GPL-3; GPL-3+ with Bison exception; LGPL-2+; public-domain |
| libpam0g | 1.5.3-5ubuntu5.5 | pam | BSD-3-clause or GPL; BSD-tcp_wrappers; Beerware; GPL-2; GPL-2+; GPL-3; GPL-3+ with Bison exception; LGPL-2+; public-domain |
| libpcre2-8-0 | 10.42-4ubuntu2.1 | pcre2 | BSD-2-clause; BSD-3-clause; BSD-3-clause-Cambridge with BINARY LIBRARY-LIKE PACKAGES exception; X11; public-domain |
| libproc2-0 | 2:4.0.4-4ubuntu3.2 | procps | GPL-2.0+; LGPL-2.0+; LGPL-2.1+ |
| libpsl5t64 | 0.21.2-1.1build1 | libpsl | Chromium; MIT; gnulib |
| librtmp1 | 2.4+20151223.gitfa8646d.1-2build7 | rtmpdump | see the file |
| libsasl2-2 | 2.1.28+dfsg1-5ubuntu3.1 | cyrus-sasl2 | BSD-2-clause; BSD-2-clause and MIT-CMU; BSD-2.2-clause; BSD-3-Clause-Attribution; BSD-3-Clause-Attribution and IBM-as-is; BSD-3-Clause-Attribution and MIT-Export; BSD-3-clause; BSD-3-clause-JANET; BSD-3-clause-JANET and BSD-3-Clause-Attribution; BSD-3-clause-PADL; BSD-3-clause-PADL and MIT-OpenVision; BSD-4-clause-UC; FSFULLR; FSFULLR and MIT-CMU; GPL-3; GPL-3+; IBM-as-is; MIT-CMU; MIT-Export; MIT-OpenVision; OpenLDAP; RSA-MD |
| libsasl2-modules-db | 2.1.28+dfsg1-5ubuntu3.1 | cyrus-sasl2 | BSD-2-clause; BSD-2-clause and MIT-CMU; BSD-2.2-clause; BSD-3-Clause-Attribution; BSD-3-Clause-Attribution and IBM-as-is; BSD-3-Clause-Attribution and MIT-Export; BSD-3-clause; BSD-3-clause-JANET; BSD-3-clause-JANET and BSD-3-Clause-Attribution; BSD-3-clause-PADL; BSD-3-clause-PADL and MIT-OpenVision; BSD-4-clause-UC; FSFULLR; FSFULLR and MIT-CMU; GPL-3; GPL-3+; IBM-as-is; MIT-CMU; MIT-Export; MIT-OpenVision; OpenLDAP; RSA-MD |
| libseccomp2 | 2.5.5-1ubuntu3.1 | libseccomp | LGPL-2.1 |
| libselinux1 | 3.5-2ubuntu2.1 | libselinux | GPL-2; public-domain |
| libsemanage-common | 3.5-1build5 | libsemanage | GPL-2; LGPL-2.1+ |
| libsemanage2 | 3.5-1build5 | libsemanage | GPL-2; LGPL-2.1+ |
| libsepol2 | 3.5-2build1 | libsepol | GPL-2; GPL-2+; LGPL-2.1+; Zlib |
| libsmartcols1 | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| libss2 | 1.47.0-2.4~exp1ubuntu4.1 | e2fsprogs | Apache-2; BSD-3-Clause; GPL or MIT-US-export; GPL-2; GPL-2+ with Texinfo exception; ISC; Kazlib; LGPL-2; Latex2e |
| libssh-4 | 0.10.6-2ubuntu0.4 | libssh | BSD-2-clause; BSD-3-clause; LGPL-2.1; LGPL-2.1+~OpenSSL; LGPL-2.1+~OpenSSL or BSD-2-clause or BSD-3-clause; public-domain |
| libssl3t64 | 3.0.13-0ubuntu3.11 | openssl | Apache-2.0; Artistic; Artistic or GPL-1+; GPL-1+ |
| libstdc++6 | 14.2.0-4ubuntu2~24.04.1 | gcc-14 | see the file |
| libsystemd0 | 255.4-1ubuntu8.16 | systemd | CC0-1.0; Expat; GPL-2 with Linux-syscall-note exception; GPL-2+; LGPL-2.1+; public-domain |
| libtasn1-6 | 4.19.0-3ubuntu0.24.04.2 | libtasn1-6 | see the file |
| libtinfo6 | 6.4+20240113-1ubuntu2 | ncurses | BSD-3-clause; MIT/X11; X11 |
| libudev1 | 255.4-1ubuntu8.16 | systemd | CC0-1.0; Expat; GPL-2 with Linux-syscall-note exception; GPL-2+; LGPL-2.1+; public-domain |
| libunistring5 | 1.1-2build1.1 | libunistring | FreeSoftware; GFDL-NIV-1.2+; GPL-2+; GPL-2+ with distribution exception; GPL-2+ with distribution exception, Expat and GPL-2+; GPL-3+; GPL-3+ or GFDL-NIV-1.2+; LGPL-3+; LGPL-3+ or GPL-2+; X11 |
| libuuid1 | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| libxxhash0 | 0.8.2-2build1 | xxhash | BSD-2-clause; BSD-2-clause or GPL-2+; GPL-2+ |
| libzstd1 | 1.5.5+dfsg2-2build1.1 | libzstd | BSD-3-clause; BSD-3-clause or GPL-2; Expat; GPL-2; zlib |
| login | 1:4.13+dfsg1-4ubuntu3.2 | shadow | BSD-3-clause; GPL-1; GPL-2+; public-domain |
| logsave | 1.47.0-2.4~exp1ubuntu4.1 | e2fsprogs | Apache-2; BSD-3-Clause; GPL or MIT-US-export; GPL-2; GPL-2+ with Texinfo exception; ISC; Kazlib; LGPL-2; Latex2e |
| mawk | 1.3.4.20240123-1build1 | mawk | CC-BY-3.0; GPL-2.0-only; X11 |
| mount | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| ncurses-base | 6.4+20240113-1ubuntu2 | ncurses | BSD-3-clause; MIT/X11; X11 |
| ncurses-bin | 6.4+20240113-1ubuntu2 | ncurses | BSD-3-clause; MIT/X11; X11 |
| openssl | 3.0.13-0ubuntu3.11 | openssl | see the file |
| passwd | 1:4.13+dfsg1-4ubuntu3.2 | shadow | BSD-3-clause; GPL-1; GPL-2+; public-domain |
| perl-base | 5.38.2-3.2ubuntu0.2 | perl | Artistic; Artistic or GPL-1+ or Artistic-dist; Artistic-2; Artistic-dist; BSD-3-clause; BSD-3-clause-GENERIC; BSD-3-clause-with-weird-numbering; BSD-4-clause-POWERDOG; BZIP; CC0-1.0; DONT-CHANGE-THE-GPL; Expat; Expat or GPL-1+ or Artistic; FSFAP; GPL-1+; GPL-1+ or Artistic; GPL-1+ or Artistic or Artistic-dist; GPL-1+ or Artistic, and BSD-3-clause-GENERIC; GPL-1+ or Artistic, and BSD-4-clause-POWERDOG; GPL-1+ or Artistic, and Expat; GPL-1+ or Artistic, and Unicode; GPL-2+; GPL-2+ or Artistic; GPL-3+-WITH-BISON-EXCEPTION; LGPL-2.1; REGCOMP; REGCOMP, and GPL-1+ or Artistic; SDBM-PUBLIC-DOMAIN; TEXT-TABS; Unicode; ZLIB |
| procps | 2:4.0.4-4ubuntu3.2 | procps | GPL-2.0+; LGPL-2.0+; LGPL-2.1+ |
| sed | 4.9-2ubuntu0.24.04.1 | sed | BSD-4-clause-UC; BSL-1; GFDL-NIV-1.3+; GPL-3+; GPL-3+ and ISC; ISC; X11; pcre |
| sensible-utils | 0.0.22 | sensible-utils | All-permissive; BSD-2-clause; GPL-2+; configure; installsh |
| sysvinit-utils | 3.08-6ubuntu3 | sysvinit | GPL-2.0; GPL-2.0+; GPL-3.0; LGPL-2.1+ |
| tar | 1.35+dfsg-3build1 | tar | GPL-2+; GPL-3+; GPL-3+ with Bison exception; LGPL-2.1+; LGPL-3+ |
| ubuntu-keyring | 2023.11.28.1 | ubuntu-keyring | see the file |
| unminimize | 0.2.1 | unminimize | GPL-2.0+ |
| util-linux | 2.39.3-9ubuntu6.5 | util-linux | BSD-3-clause; BSD-4-clause; BSLA; GPL-2; GPL-2+; GPL-3+; LGPL; LGPL-2+; LGPL-2.1+; LGPL-3+; MIT; public-domain |
| zlib1g | 1:1.3.dfsg-3.1ubuntu2.1 | zlib | Zlib |
