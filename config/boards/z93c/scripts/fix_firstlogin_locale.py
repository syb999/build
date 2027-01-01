#!/usr/bin/env python3
"""Patch Armbian first-login language/region/timezone selection for Z93C.

Stock armbian-firstlogin guesses both timezone and locale from the public IP
address (ipwhois.app) and, when that guess is a single locale (for example a
US IP -> en_US.UTF-8), silently selects it without asking.  Z93C needs a manual
language/region and timezone choice at first setup instead of an IP-based
default, and must never fall into the stock bug where an empty locale list
compiles every locale in /etc/locale.gen (hours at 100% CPU on RK3568).

This patch:
- replaces the IP-based "Set user language based on your location?" flow with
  an interactive Chinese/English language/region menu (no automatic US choice);
- offers a manual timezone menu instead of using the detected timezone;
- validates LOCALES before editing /etc/locale.gen / calling locale-gen.
"""
import sys
from pathlib import Path

MARKER = "Z93C: manual locale/region menu"

NEW_BLOCK = r'''	# Z93C: manual locale/region menu (no IP-based US default).
	TZDATA=""
	CCODE=""
	LOCALES=""
	if [ -n "${PRESET_LOCALE}" ]; then
		LOCALES="${PRESET_LOCALE}"
	else
		printf '\n请选择系统语言/地区（不会根据 IP 自动选择地区，必须手动选择）:\n'
		PS3='请输入编号: '
		select opt in \
			"zh_CN.UTF-8  简体中文（中国）" \
			"zh_TW.UTF-8  繁體中文（台灣）" \
			"en_US.UTF-8  English (United States)" \
			"其他语言/地区 (Other)" \
			"跳过，不生成语言 (Skip generating locales)"; do
			case "${REPLY}" in
				1) LOCALES="zh_CN.UTF-8"; break ;;
				2) LOCALES="zh_TW.UTF-8"; break ;;
				3) LOCALES="en_US.UTF-8"; break ;;
				4)
					ALL_LOCALES=$(awk '$2 ~ /UTF-8$/ {print $1}' /usr/share/i18n/SUPPORTED | sort -u)
					readarray -t options <<< "${ALL_LOCALES}"
					PS3='请输入编号（全部 UTF-8 语言/地区）: '
					select opt2 in "${options[@]}"; do
						if [ -n "${opt2}" ]; then
							LOCALES="${opt2}"
							break
						fi
						echo "无效编号: ${REPLY}"
					done
					break ;;
				5) LOCALES="Skip generating locales"; break ;;
				*) echo "无效编号: ${REPLY}" ;;
			esac
		done
	fi

	if [[ "${LOCALES}" != *Skip* ]]; then
		if [ -n "${PRESET_TIMEZONE}" ]; then
			TZDATA="${PRESET_TIMEZONE}"
		else
			printf '\n请选择时区/地区（不会根据 IP 自动选择时区）:\n'
			PS3='请输入编号（时区）: '
			select tzopt in \
				"Asia/Shanghai  中国标准时间 (UTC+8)" \
				"Asia/Hong_Kong  香港时间" \
				"Asia/Taipei  台北时间" \
				"UTC  协调世界时" \
				"其他时区 (tzselect)"; do
				case "${REPLY}" in
					1) TZDATA="Asia/Shanghai"; break ;;
					2) TZDATA="Asia/Hong_Kong"; break ;;
					3) TZDATA="Asia/Taipei"; break ;;
					4) TZDATA="UTC"; break ;;
					5) TZDATA=$(tzselect | tail -1); [ -n "${TZDATA}" ] && break ;;
					*) echo "无效编号: ${REPLY}" ;;
				esac
			done
		fi
	fi

'''

OLD_GUARD = """\tif [[ "${LOCALES}" != *Skip* ]]; then"""
NEW_GUARD = """\tif [[ -n "${LOCALES}" && "${LOCALES}" != *Skip* ]]; then"""

OLD_GEN = """\t\t# generate locales
\t\tsed -i 's/# '"${LOCALES}"'/'\"${LOCALES}\"'/' /etc/locale.gen
\t\techo -e \"Generating locales: \\x1B[92m${LOCALES}\\x1B[0m\"
\t\tlocale-gen \"${LOCALES}\" > /dev/null 2>&1"""

NEW_GEN = """\t\t# generate locales (Z93C: validate before editing locale.gen; an
\t\t# empty/bogus LOCALES used to enable and compile every locale)
\t\tif [[ ! "${LOCALES}" =~ ^[A-Za-z0-9_.@-]+$ ]]; then
\t\t\techo "Invalid locale: ${LOCALES}"
\t\t\tLOCALES=""
\t\tfi
\t\tif [[ -n "${LOCALES}" ]]; then
\t\t\tgrep -qE "^#? *${LOCALES}[[:space:]]" /etc/locale.gen || echo "${LOCALES} UTF-8" >> /etc/locale.gen
\t\t\tsed -i 's/^# *'"${LOCALES}"' *$/'\"${LOCALES}\"'/' /etc/locale.gen
\t\t\techo -e \"Generating locales: \\x1B[92m${LOCALES}\\x1B[0m\"
\t\t\tlocale-gen \"${LOCALES}\" > /dev/null 2>&1
\t\tfi"""


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} SDCARD", file=sys.stderr)
        return 2
    p = Path(sys.argv[1]) / "usr/lib/armbian/armbian-firstlogin"
    if not p.is_file():
        print(f"error: missing {p}", file=sys.stderr)
        return 1
    s = p.read_text()
    if MARKER in s:
        print(f"already patched: {p}")
        return 0

    g = s.find("# Grab IP once again")
    if g < 0:
        print("error: geolocation section not found", file=sys.stderr)
        return 1
    try:
        a = s.index('\tunset response', g)
        b = s.index('\tif [[ "${LOCALES}" != *Skip* ]]; then', a)
    except ValueError:
        print("error: locale decision block not found", file=sys.stderr)
        return 1
    s = s[:a] + NEW_BLOCK + s[b:]

    if OLD_GUARD not in s:
        print("error: locale Skip guard not found", file=sys.stderr)
        return 1
    s = s.replace(OLD_GUARD, NEW_GUARD)

    if OLD_GEN not in s:
        print("error: locale generation block not found", file=sys.stderr)
        return 1
    s = s.replace(OLD_GEN, NEW_GEN, 1)

    p.write_text(s)
    p.chmod(0o755)
    print(f"patched {p}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
