# bash completion for opencc, the Open Chinese Convert command line tool.
#
# Install as "opencc" in a bash-completion completions directory (for example
# /usr/share/bash-completion/completions/opencc), or source this file from
# ~/.bashrc.

# Appends file (-f) or directory (-d) names matching $2 to COMPREPLY, split
# on newlines only so that names containing spaces stay intact.
_opencc_files() {
    local IFS=$'\n'
    COMPREPLY+=($(compgen "$1" -- "$2"))
}

_opencc() {
    local cur prev
    cur=${COMP_WORDS[COMP_CWORD]}
    prev=${COMP_WORDS[COMP_CWORD-1]}
    COMPREPLY=()

    # "--resource-zip=FILE": with "=" in COMP_WORDBREAKS (the default), bash
    # passes "=" and the value as separate words.
    if [[ $cur == = && $prev == --resource-zip ]]; then
        cur=
    elif [[ $prev == = && ${COMP_WORDS[COMP_CWORD-2]} == --resource-zip ]]; then
        prev=--resource-zip
    fi

    case "$prev" in
        -c|--config)
            # Built-in configurations (data/config/*.json), then local files.
            COMPREPLY=($(compgen -W 'hk2s.json hk2sp.json hk2t.json jp2t.json
                s2hk.json s2hkp.json s2seal.json s2t.json s2tw.json
                s2twp.json seal2t.json t2hk.json t2jp.json t2s.json
                t2seal.json t2tw.json tw2s.json tw2sp.json tw2t.json' \
                -- "$cur"))
            _opencc_files -f "$cur"
            return 0
            ;;
        -i|--input|-o|--output|--measured_result|--resource-zip)
            _opencc_files -f "$cur"
            return 0
            ;;
        --path)
            _opencc_files -d "$cur"
            return 0
            ;;
        --noflush)
            COMPREPLY=($(compgen -W '0 1' -- "$cur"))
            return 0
            ;;
    esac

    COMPREPLY=($(compgen -W '-c --config -i --input -o --output --noflush
        --in-place --path --measured_result --segmentation --inspect
        --ambiguities --include-tofu-risk-dictionaries --resource-zip
        -h --help --version' -- "$cur"))
}

complete -o filenames -F _opencc opencc
