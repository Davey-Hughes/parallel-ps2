# Inputs: an strace -f -y log and the owned work tree, cache, initial cwd,
# and already-open diagnostic log. Ignore frontend setup before its marker.
function within(path, dir) {
	return path == dir || index(path, dir "/") == 1
}

function absolute(path, base,    parts, names, n, top, i, result) {
	if (substr(path, 1, 1) != "/")
		path = base "/" path
	n = split(path, parts, "/")
	for (i = 1; i <= n; i++) {
		if (parts[i] == "" || parts[i] == ".")
			continue
		if (parts[i] == "..") {
			if (top > 0)
				top--
		} else
			names[++top] = parts[i]
	}
	for (i = 1; i <= top; i++)
		result = result "/" names[i]
	return result == "" ? "/" : result
}

function annotated(text) {
	return match(text, /<\/[^>]*>/) ? substr(text, RSTART + 1, RLENGTH - 2) : ""
}

# Extract pathname arguments and the dirfd annotation immediately before
# each one. The open flags follow the first pathname, not the dirfd.
function path_args(args,    count, path, base, prefix) {
	while (match(args, /"([^"\\]|\\.)*"/)) {
		path = substr(args, RSTART + 1, RLENGTH - 2)
		prefix = substr(args, 1, RSTART - 1)
		args = substr(args, RSTART + RLENGTH)
		base = annotated(prefix)
		paths[++count] = absolute(path, base == "" ? cwd : base)
		if (count == 1)
			open_flags = args
	}
	return count
}

function shm_path(path) {
	return path ~ /^\/dev\/shm\/(pcsx2_|GS\.mem\.)[^/]+$/
}

function syscall(line,    call, args, result, failed, i, n, fdargs, path, in_work, in_cache, writing) {
	if (line ~ /^write(v)?\(1<.*" *saveapi cache audit begin/) {
		markers++
		return
	}
	if (!markers || !match(line, /^[[:alnum:]_]+\(/))
		return
	call = substr(line, 1, RLENGTH - 1)
	args = substr(line, RLENGTH + 1)
	# Match the return value, not an equals sign inside a path or buffer.
	result = args
	sub(/^.*\) += /, "", result)
	failed = result ~ /^-1 /
	paths[1] = paths[2] = ""

	if (call ~ /^(chdir|fchdir)$/ && result == "0") {
		print "FAIL " key ": cwd changed during audit: " line
		bad = 1
	} else if (call ~ /^(open|openat|openat2|creat)$/) {
		open_flags = ""
		n = path_args(args)
		path = paths[1]
		writing = call == "creat" || open_flags ~ /O_(WRONLY|RDWR|CREAT|TRUNC|APPEND|TMPFILE)/
		if (shm_path(path) && open_flags ~ /O_CREAT/ && open_flags ~ /O_EXCL/) {
			shm_attempts++
			if (result ~ /^[0-9]+([< ]|$)/) {
				created[path]++
				shm_created++
			} else if (!failed)
				bad = 1
			return
		}
		if (!writing && n && within(path, cache))
			cache_reads++
		if (!writing)
			return
	} else if (call ~ /^(mkdir(at)?|rmdir|unlink(at)?|rename(at2?)?|link(at)?|symlink(at)?|mknod(at)?|truncate|chmod|fchmodat2?|chown|lchown|fchownat|utime|utimes|futimesat|utimensat|(l)?(set|remove)xattr)$/) {
		n = path_args(args)
		if (call ~ /^symlink/)
			paths[1] = paths[2] # The target string is data.
		if (call ~ /^unlink/ && shm_path(paths[1])) {
			if (result == "0") {
				unlinked[paths[1]]++
				shm_unlinked++
			} else {
				print "FAIL " key ": named shared-memory unlink: " line
				bad = 1
			}
			return
		}
	} else if (call ~ /^(write(v)?|pwrite(64|v2?)|ftruncate|fallocate|fsync|fdatasync|fchmod|fchown|fsetxattr|fremovexattr|copy_file_range|splice|sendfile|mmap2?)$/) {
		split(args, fdargs, /, */)
		i = call ~ /^(copy_file_range|splice)$/ ? 3 : 1
		if (call ~ /^mmap/) {
			if (fdargs[3] !~ /PROT_WRITE/ || fdargs[4] !~ /MAP_SHARED/)
				return
			i = 5
		}
		path = annotated(fdargs[i])
		# stdout/stderr are captured by the fixture outside the tracee.
		if (call ~ /^write/ && fdargs[1] ~ /^[12]</ && path == diagnostic)
			return
		paths[1] = path
		n = 1
	} else
		return

	for (i = 1; i <= n; i++) {
		in_work = in_work || within(paths[i], root)
		in_cache = in_cache || within(paths[i], cache)
	}
	if (in_work) {
		mutations++
		failed_mutations += failed
		if (mode == "secondary")
			print "  " key " mutation: " line
	}
	if (in_cache)
		cache_mutations++
}

{
	pid = $1
	line = $0
	sub(/^[0-9]+ +/, "", line)
	if (sub(/ *<unfinished \.\.\.>$/, "", line)) {
		pending[pid] = line
		next
	}
	if (sub(/^<\.\.\. [[:alnum:]_]+ resumed>/, "", line)) {
		line = pending[pid] line
		delete pending[pid]
	}
	syscall(line)
}

END {
	if (markers != 1)
		print "FAIL " key ": expected one audit start marker, got " markers
	for (pid in pending)
		syscall(pending[pid])
	for (path in created)
		if (created[path] != unlinked[path]) {
			print "FAIL " key ": named shared-memory create without paired unlink: " path
			bad = 1
		}
	for (path in unlinked)
		if (!(path in created)) {
			print "FAIL " key ": named shared-memory unlink without paired create: " path
			bad = 1
		}
	printf "%s: %u cache read opens, %u cache mutation attempts; %u owned mutation attempts (%u failed); named shm %u attempts, %u created, %u unlinked\n", \
		key, cache_reads, cache_mutations, mutations, failed_mutations, shm_attempts, shm_created, shm_unlinked
	exit (bad || markers != 1 ||
		(mode == "probe" && (mutations != 6 || cache_mutations != 1 || failed_mutations != 2)) ||
		(mode == "primary" && !cache_mutations) ||
		(mode == "secondary" && (mutations || cache_reads)))
}
