# fish completion for opencc, the Open Chinese Convert command line tool.
#
# Install as "opencc.fish" in a fish completions directory (for example
# /usr/share/fish/vendor_completions.d or ~/.config/fish/completions).

# opencc takes no positional arguments.
complete -c opencc -f

# Built-in configurations (data/config/*.json), then local files.
set -l opencc_configs hk2s.json hk2sp.json hk2t.json jp2t.json s2hk.json \
    s2hkp.json s2seal.json s2t.json s2tw.json s2twp.json seal2t.json \
    t2hk.json t2jp.json t2s.json t2seal.json t2tw.json tw2s.json tw2sp.json \
    tw2t.json
complete -c opencc -s c -l config -r -F -d 'Configuration file' \
    -a "$opencc_configs"
complete -c opencc -s i -l input -r -F -d 'Read original text from file'
complete -c opencc -s o -l output -r -F -d 'Write converted text to file'
complete -c opencc -l noflush -x -a '0 1' -d 'Disable flush for every line'
complete -c opencc -l in-place -d 'Allow overwriting the input file'
complete -c opencc -l path -x -a '(__fish_complete_directories)' \
    -d 'Additional path to locate config and dictionary files'
complete -c opencc -l measured_result -r -F \
    -d 'Write measured timing results as JSON to file'
complete -c opencc -l segmentation -d 'Output segmentation result as JSON'
complete -c opencc -l inspect -d 'Output full inspection result as JSON'
complete -c opencc -l ambiguities \
    -d 'Stream JSONL records marking ambiguous spans'
complete -c opencc -l include-tofu-risk-dictionaries \
    -d 'Include dictionaries that may output missing-glyph characters'
complete -c opencc -l resource-zip -r -F \
    -d 'Load config and dictionary files from a resource zip'
complete -c opencc -s h -l help -d 'Display usage information and exit'
complete -c opencc -l version -d 'Display version information and exit'
