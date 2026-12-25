# shellcheck shell=sh
# Apply systemd tmpfiles type w and w+ lines under $1.
# A w line writes its argument only when the target already exists.
apply_tmpfiles() {
	root=$1
	dir=$root/usr/lib/tmpfiles.d
	[ -d "$dir" ] || return 0
	for conf in "$dir"/*; do
		[ -f "$conf" ] || continue
		while IFS= read -r line || [ -n "$line" ]; do
			case $line in
			'' | \#*) continue ;;
			esac
			set -f
			# shellcheck disable=SC2086
			set -- $line
			set +f
			[ "$#" -ge 7 ] || continue
			kind=$1
			path=$2
			shift 6
			case $kind in
			w | w+)
				[ -e "$root$path" ] || continue
				printf '%s\n' "$*" >"$root$path"
				;;
			esac
		done <"$conf"
	done
}
