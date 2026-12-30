# Bash completion for dczen. The options come from "dczen --help", so they always
# match the installed version.
_dczen()
{
	local cur=${COMP_WORDS[COMP_CWORD]} prev=${COMP_WORDS[COMP_CWORD-1]}
	local words

	COMPREPLY=()
	case $prev in
	-w|--work|-b|--break|-l|--long-break|-r|--rounds|-t|--theme|weeks)
		return ;;
	--colors)
		words="0 16 256 24bit" ;;
	status)
		words="--json" ;;
	*)
		words="start pause toggle skip stop status weeks"
		[[ $cur == -* ]] && words=$("$1" --help 2>/dev/null |
			grep -o '^  [ -][^ ]* *--[a-z-]*' | grep -o -e '--.*') ;;
	esac
	mapfile -t COMPREPLY < <(compgen -W "$words" -- "$cur")
}
complete -F _dczen dczen
