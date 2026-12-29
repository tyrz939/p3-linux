export PATH="/usr/sbin:/usr/bin:/sbin:/bin"
export PS1='\u@\h:\w\$ '
# Fall back cleanly when SSHing from modern terminals (ghostty/alacritty/foot)
if [ -n "${TERM:-}" ] && ! infocmp "$TERM" >/dev/null 2>&1; then
  export TERM=xterm-256color
fi
alias ll='ls -alh'
alias gpu='lspci -nnvv -d 10de:'
