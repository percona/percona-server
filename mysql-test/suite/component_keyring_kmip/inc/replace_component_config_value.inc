# Replaces the value of a string option in the configuration file written by
# create_component_config.inc, for example to give it a value of another
# JSON type.
#
# Expects these variables, set with --let so that they are also exported:
#   KMIP_COMPONENT_CONFIG_FILE  path of the configuration file
#   KMIP_COMPONENT_OPTION       name of the option
#   KMIP_COMPONENT_OPTION_JSON  new value, as JSON text, e.g. 42

--perl
  use strict;
  my $file = $ENV{'KMIP_COMPONENT_CONFIG_FILE'};
  my $name = $ENV{'KMIP_COMPONENT_OPTION'};
  my $value = $ENV{'KMIP_COMPONENT_OPTION_JSON'};
  open my $fh, '<', $file or die "Cannot read $file: $!";
  my $config = do { local $/; <$fh> };
  close $fh or die "Cannot close $file: $!";
  $config =~ s/"\Q$name\E": "(?:[^"\\]|\\.)*"/"$name": $value/
    or die "No string option $name in $file";
  open $fh, '>', $file or die "Cannot write $file: $!";
  print $fh $config or die "Cannot write $file: $!";
  close $fh or die "Cannot close $file: $!";
EOF
