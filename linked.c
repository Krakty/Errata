''')
rep('''./loaded || failures=$((failures + 1))
''','''./loaded || failures=$((failures + 1))
gcc -shared -fPIC -O2 small1.c -o libsmall1.so || exit 2
gcc -shared -fPIC -O2 small2.c -o libsmall2.so || exit 2
gcc -O2 small.c -o small -lpthread || exit 2
./small || failures=$((failures + 1))
''')
open(p,'w').write(s)
