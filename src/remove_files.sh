export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
set -o pipefail

refuse() {
    printf '%s\n' "$*" >&2
    return 65
}

no_mounts() {
    local target=$1 id parent device root encoded mount rest
    [[ -r /proc/self/mountinfo ]] || return 1
    while IFS=' ' read -r id parent device root encoded rest; do
        [[ -n $encoded ]] || return 1
        printf -v mount '%b' "$encoded"
        if [[ $mount == "$target" || $mount == "$target/"* ]]; then
            return 1
        fi
    done < /proc/self/mountinfo
}

target_state() {
    local kind=$1 name=$2 absolute=$3 tool
    stat --printf '%d:%i\0' -- . || return 1
    no_mounts "$absolute" || return 1
    for tool in pacman dpkg-query rpm xbps-query apk eopkg; do
        printf '%s\0' "$(type -P "$tool")" || return 1
    done
    if [[ $kind == app-dir ]]; then
        [[ $absolute == /opt/* && -d $name && ! -L $name ]] || return 1
        find -P "$name" -xdev -print0 | sort -z |
            xargs -0 -r stat --printf '%n\0%d:%i:%f:%u:%g:%s:%y:%z\0%N\0' --
    else
        [[ -f $name || -L $name ]] || return 1
        stat --printf '%n\0%d:%i:%f:%u:%g:%s:%y:%z\0%N\0' -- "$name"
    fi
}

fingerprint() {
    local digest
    digest=$(target_state "$@" | sha256sum) || return 1
    printf '%s\n' "${digest%% *}"
}

check_package_batch() {
    local tool=$1 output status=0 path line index matched
    shift
    local -a patterns=()
    case $tool in
        pacman)
            output=$(pacman -Qqo -- "$@" 2>&1) || status=$?
            for path; do
                patterns+=("error: No package owns $path")
            done
            ;;
        dpkg-query)
            for path; do
                path=${path//\\/\\\\}
                path=${path//\*/\\*}
                path=${path//\?/\\?}
                path=${path//\[/\\[}
                patterns+=("$path")
            done
            output=$(dpkg-query -S -- "${patterns[@]}" 2>&1) || status=$?
            for index in "${!patterns[@]}"; do
                patterns[index]="dpkg-query: no path found matching pattern ${patterns[index]}"
            done
            ;;
        rpm)
            output=$(rpm -qf -- "$@" 2>&1) || status=$?
            for path; do
                patterns+=("file $path is not owned by any package")
            done
            ;;
    esac
    [[ $status == 1 || ( $tool != dpkg-query && $status == $# ) ]] || return 1
    while IFS= read -r line; do
        matched=false
        for index in "${!patterns[@]}"; do
            if [[ $line == "${patterns[index]}" ]]; then
                unset 'patterns[index]'
                matched=true
                break
            fi
        done
        "$matched" || return 1
    done <<< "$output"
    (( ${#patterns[@]} == 0 ))
}

check_other_packages() {
    local path=$1 pattern=$1 output status
    if command -v xbps-query >/dev/null; then
        pattern=${pattern//\\/\\\\}
        pattern=${pattern//\*/\\*}
        pattern=${pattern//\?/\\?}
        pattern=${pattern//\[/\\[}
        output=$(xbps-query -o "$pattern" 2>&1) && [[ -z $output ]] || return 1
    fi
    if command -v apk >/dev/null; then
        status=0
        output=$(apk info --who-owns "$path" 2>&1) || status=$?
        [[ $status == 1 && $output == "ERROR: $path: Could not find owner package" ]] || return 1
    fi
    if command -v eopkg >/dev/null; then
        status=0
        output=$(eopkg search-file -q "$path" 2>&1) || status=$?
        [[ $status == 0 || $status == 1 ]] || return 1
        [[ $output == "Path '$path' does not belong to an installed package" ||
           $output == "Error: Path '$path' does not belong to an installed package" ]] || return 1
    fi
}

check_packages() {
    local tool path offset
    local -a paths=()
    while IFS= read -r -d '' path; do
        paths+=("$path")
        check_other_packages "$path" || return 1
    done
    for tool in pacman dpkg-query rpm; do
        command -v "$tool" >/dev/null || continue
        for (( offset=0; offset<${#paths[@]}; offset+=64 )); do
            check_package_batch "$tool" "${paths[@]:offset:64}" || return 1
        done
    done
}

handle_target() (
    local_action=$1 kind=$2 path=$3 expected=$4
    case $kind in
        app-dir|appimage|file|desktop|icon) ;;
        *) refuse "无法识别卸载目标类型 $kind"; return ;;
    esac
    parent=${path%/*}
    [[ -n $parent ]] || parent=/
    [[ $path == /* && ${path##*/} != . && ${path##*/} != .. && -n ${path##*/} ]] || return 65
    cd -P -- "$parent" || return 65
    IFS= read -r -d '' cwd < <(realpath -ez -- .) || return 65
    [[ $cwd == "$parent" ]] || return 65
    name="./${path##*/}"
    actual=$(fingerprint "$kind" "$name" "$path") || {
        refuse "无法核对卸载目标 $path"
        return
    }
    if [[ $local_action == snapshot ]]; then
        printf '%s\n' "$actual"
        return
    fi
    [[ $actual == "$expected" ]] || {
        refuse "卸载目标已变化，请重新生成命令 $path"
        return
    }
    if [[ $local_action == check ]]; then
        if [[ $kind == app-dir ]]; then
            find -P "$path" -xdev -print0 | check_packages
        else
            printf '%s\0' "$path" | check_packages
        fi || {
            refuse "无法确认系统包归属 $path"
            return
        }
    elif [[ $kind == app-dir ]]; then
        rm -r --one-file-system -- "$name"
    else
        rm -f -- "$name"
    fi
)

mode=${1-}
[[ $mode == snapshot || $mode == remove ]] || exit 64
shift
if [[ $mode == snapshot ]]; then
    (( $# > 0 && $# % 2 == 0 )) || exit 64
    while (( $# )); do
        handle_target snapshot "$1" "$2" '' || exit $?
        shift 2
    done
else
    (( $# > 0 && $# % 3 == 0 )) || exit 64
    targets=("$@")
    while (( $# )); do
        handle_target check "$1" "$2" "$3" || exit $?
        shift 3
    done
    set -- "${targets[@]}"
    while (( $# )); do
        handle_target remove "$1" "$2" "$3" || exit $?
        shift 3
    done
fi
