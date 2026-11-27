#include "state.h"
#include "util.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

int state_dir(bool rootless, char *out)
{
	const char *env = getenv("MINIBOX_STATE_DIR");
	int n;

	if (env && *env)
		n = snprintf(out, PATH_MAX, "%s", env);
	else if (!rootless)
		n = snprintf(out, PATH_MAX, "/var/lib/minibox");
	else if ((env = getenv("XDG_DATA_HOME")) && *env)
		n = snprintf(out, PATH_MAX, "%s/minibox", env);
	else if ((env = getenv("HOME")) && *env)
		n = snprintf(out, PATH_MAX, "%s/.local/share/minibox", env);
	else {
		log_error("cannot find a state directory; set MINIBOX_STATE_DIR");
		return -1;
	}

	if (n < 0 || n >= PATH_MAX) {
		log_error("state directory path too long");
		return -1;
	}
	if (out[0] != '/') {
		log_error("state directory must be an absolute path: %s", out);
		return -1;
	}
	return 0;
}
