### Fixes to IOC shell tab completion of record names

Pressing tab on a record name argument in the IOC shell
before any DBD file had been loaded
(for example in an IOC started without a startup script)
crashed the IOC.
This affected every release since tab completion was added in 7.0.8.
