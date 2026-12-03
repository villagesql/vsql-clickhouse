# Skips the test unless a ClickHouse server answers on 127.0.0.1:8123.
# Source it from a test as ../include/have_clickhouse.inc.
--perl
use strict;
use IO::Socket::INET;
my $up = 0;
my $sock = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => 8123,
                                 Proto => 'tcp', Timeout => 3);
if ($sock) {
  print $sock "GET /ping HTTP/1.0\r\n\r\n";
  local $/;
  my $reply = <$sock> // '';
  $up = 1 if $reply =~ /Ok\./;
  close($sock);
}
open(my $fh, '>', "$ENV{MYSQLTEST_VARDIR}/tmp/have_clickhouse_result.inc")
  or die;
print $fh "let \$clickhouse_up = $up;\n";
close($fh);
EOF
--source $MYSQLTEST_VARDIR/tmp/have_clickhouse_result.inc
--remove_file $MYSQLTEST_VARDIR/tmp/have_clickhouse_result.inc
if (!$clickhouse_up)
{
  --skip Needs a ClickHouse server on 127.0.0.1:8123
}
