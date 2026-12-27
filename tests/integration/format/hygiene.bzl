SH_TOOLCHAIN = "@bazel_tools//tools/sh:toolchain_type"

WINDOWS_ATTRS = {"_windows": attr.label(default = "@platforms//os:windows")}

def is_windows(ctx):
    return ctx.target_platform_has_constraint(ctx.attr._windows[platform_common.ConstraintValueInfo])

def windows_launcher(ctx, script):
    """Returns a batch file that runs a Bash test script, which Windows cannot execute directly."""
    launcher = ctx.actions.declare_file(ctx.label.name + ".bat")
    ctx.actions.write(launcher, "@\"%s\" \"%s\"\r\n" % (ctx.toolchains[SH_TOOLCHAIN].path, script.short_path), is_executable = True)
    return launcher

def _repository_hygiene_test(ctx):
    if is_windows(ctx):
        executable = windows_launcher(ctx, ctx.file.script)
    else:
        executable = ctx.actions.declare_file(ctx.label.name)
        ctx.actions.symlink(output = executable, target_file = ctx.file.script, is_executable = True)
    return DefaultInfo(executable = executable, runfiles = ctx.runfiles(files = [ctx.file.script] + ctx.files.data))

repository_hygiene_test = rule(
    implementation = _repository_hygiene_test,
    attrs = {
        "script": attr.label(allow_single_file = [".sh", ".py"], mandatory = True),
        "data": attr.label_list(allow_files = True),
    } | WINDOWS_ATTRS,
    test = True,
    toolchains = [SH_TOOLCHAIN],
)
