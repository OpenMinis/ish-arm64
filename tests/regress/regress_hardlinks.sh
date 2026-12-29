#!/bin/sh
# Hard links as a guest sees them. Run in a fakefs guest: ish -f ROOT /bin/sh < regress_hardlinks.sh
# Once as it is, and once with ISH_NO_HARDLINKS=1 (fs/fake-links.c): both print the same.
d=/root/hl.$$; mkdir -p $d/sub && cd $d || exit 1
bad=0; ok=0
is() { if [ "$2" = "$3" ]; then ok=$((ok+1)); else bad=$((bad+1)); echo "FAIL $1: got '$2', want '$3'"; fi; }
ino() { stat -c %i "$1"; }
echo one > a; chmod 640 a
is "one name" "$(stat -c '%h %a %s' a)" "1 640 4"
ln a b; is "two names" "$(stat -c '%h %a %s' a)-$(stat -c '%h %a %s' b)" "2 640 4-2 640 4"
is "same inode" "$(ino a)" "$(ino b)"
echo two >> b; is "same content" "$(cat a | tr '\n' ' ')" "one two "
chmod 755 b; is "same mode" "$(stat -c %a a)" 755
ln b sub/c; is "third, in another folder" "$(stat -c %h a)" 3
mv sub sub2; is "its folder renamed" "$(cat sub2/c | tail -1)" two
mkdir -p deep/er; mv sub2/c deep/er/c; is "moved deeper" "$(cat deep/er/c | head -1)" one
rm a; is "first name removed" "$(stat -c %h b)-$(cat b | head -1)" "2-one"
ln b a 2>/dev/null; is "linked again" "$(stat -c %h b)" 3
(ln b a) 2>/dev/null; is "a taken name" "$?" 1
(ln deep x) 2>/dev/null; is "a folder" "$?" 1
(ln nothing x) 2>/dev/null; is "a missing file" "$?" 1
is "nothing left behind" "$([ -e x ] && echo x)" ""
ln -s target sl; ln sl sl2; is "a symbolic link" "$(readlink sl2)-$(stat -c %h sl2)" "target-2"
echo new > n; mv n a; is "replaced by a rename" "$(stat -c %h b)-$(cat a)" "2-new"
mv b b2; mv b2 b; is "renamed and back" "$(stat -c %h b)" 2
ln b e; mv b e; is "renamed onto itself" "$([ -e b ] && echo there)$(stat -c %h e)" "there3"
exec 3< e; rm -f b e deep/er/c; is "read after the last name" "$(cat <&3 | tr '\n' ' ')" "one two "
exec 3<&-
cp /bin/busybox busybox1; ln busybox1 busybox2; is "run by its second name" "$(./busybox2 echo hi)" hi
is "its path" "$(./busybox2 readlink /proc/self/exe | tr 2 1)" "$(echo $d/busybox1 | tr 2 1)"
: > big; ln big big2; dd if=/dev/zero of=big2 bs=1k count=3 2>/dev/null; is "size through the other name" "$(stat -c %s big)" 3072
truncate -s 5 big; is "cut short" "$(stat -c %s big2)" 5
touch -d @1000 big; is "time" "$(stat -c %Y big2)" 1000
i=0; while [ $i -lt 40 ]; do ln big l$i; i=$((i+1)); done; is "forty more" "$(stat -c %h big2)" 42
is "listed once each" "$(ls | grep -c '^l[0-9]')" 40
rm -f l*; is "and gone" "$(stat -c %h big)" 2
is "tar keeps them" "$(tar cf - big big2 | tar tvf - | grep -c -e 'link to' -e '-> big')" 1
[ -n "$KEEP" ] && { mkdir -p /root/kept; echo kept > /root/kept/one; ln /root/kept/one /root/kept/two; }
cd /; rm -rf $d; echo "$ok passed, $bad failed"
[ $bad = 0 ]
