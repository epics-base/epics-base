### Report where a truncated database file ends

GitHub [issue #1033](https://github.com/epics-base/epics-base/issues/1033)

When a database file ended before a brace or parenthesis was closed,
the syntax error did not say which file was at fault.
It now gives the file name and the number of the last line,
like the other syntax errors do.
