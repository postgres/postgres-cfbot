#!/usr/bin/perl
#----------------------------------------------------------------------
#
# Generate node support files:
# - nodetags.h
# - nodemetadata.data.c (field metadata driving copy/equal/out/read)
# - copyfuncs, equalfuncs, readfuncs, outfuncs switches for custom nodes
# - queryjumblefuncs
#
# Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 1994, Regents of the University of California
#
# src/backend/nodes/gen_node_support.pl
#
#----------------------------------------------------------------------

use strict;
use warnings FATAL => 'all';

use File::Basename;
use Getopt::Long;

use FindBin;
use lib "$FindBin::RealBin/../catalog";

use Catalog;    # for RenameTempFile

my $output_path = '.';

GetOptions('outdir:s' => \$output_path)
  or die "$0: wrong arguments";


# Test whether first argument is element of the list in the second
# argument
sub elem
{
	my $x = shift;
	return grep { $_ eq $x } @_;
}


# This list defines the canonical set of header files to be read by this
# script, and the order they are to be processed in.  We must have a stable
# processing order, else the NodeTag enum's order will vary, with catastrophic
# consequences for ABI stability across different builds.
#
# Currently, the various build systems also have copies of this list,
# so that they can do dependency checking properly.  In future we may be
# able to make this list the only copy.  For now, we just check that
# it matches the list of files passed on the command line.
my @all_input_files = qw(
  nodes/nodes.h
  nodes/primnodes.h
  nodes/parsenodes.h
  nodes/pathnodes.h
  nodes/plannodes.h
  nodes/execnodes.h
  access/amapi.h
  access/cmptype.h
  access/sdir.h
  access/tableam.h
  access/tsmapi.h
  commands/event_trigger.h
  commands/trigger.h
  executor/tuptable.h
  foreign/fdwapi.h
  nodes/bitmapset.h
  nodes/extensible.h
  nodes/lockoptions.h
  nodes/miscnodes.h
  nodes/replnodes.h
  nodes/supportnodes.h
  nodes/value.h
  utils/rel.h
);

# Nodes from these input files are automatically treated as nodetag_only.
# In the future we might add explicit pg_node_attr labeling to some of these
# files and remove them from this list, but for now this is the path of least
# resistance.
my @nodetag_only_files = qw(
  nodes/execnodes.h
  access/amapi.h
  access/sdir.h
  access/tableam.h
  access/tsmapi.h
  commands/event_trigger.h
  commands/trigger.h
  executor/tuptable.h
  foreign/fdwapi.h
  nodes/lockoptions.h
  nodes/miscnodes.h
  nodes/replnodes.h
  nodes/supportnodes.h
);

# output file names
my @output_files;

# collect node names
my @node_types = qw(Node);
# collect info for each node type
my %node_type_info;

# node types we don't want copy support for
my @no_copy;
# node types we don't want equal support for
my @no_equal;
# node types we don't want query jumble support for
my @no_query_jumble;
# node types we don't want read support for
my @no_read;
# node types we don't want read/write support for
my @no_read_write;
# node types that have handmade read/write support
my @special_read_write;
# node types we don't want any support functions for, just node tags
my @nodetag_only;

# types that are copied by straight assignment
my @scalar_types = qw(
  bool char double int int8 int16 int32 int64 long uint8 uint16 uint32 uint64
  AclMode AttrNumber Cardinality Cost Index Oid RelFileNumber Selectivity Size StrategyNumber SubTransactionId TimeLineID XLogRecPtr
);

# collect enum types
my @enum_types;

# collect types that are abstract (hence no node tag, no support functions)
my @abstract_types = qw(Node);

# Special cases that either don't have their own struct or the struct
# is not in a header file.  We generate node tags for them, but
# they otherwise don't participate in node support.
my @extra_tags = qw(
  IntList OidList XidList
  AllocSetContext GenerationContext SlabContext BumpContext
  TIDBitmap
  WindowObjectData
);

# This is a regular node, but we skip parsing it from its header file
# since we won't use its internal structure here anyway.
push @node_types, qw(List);
# Lists are specially treated in all five support files, too.
# (Ideally we'd mark List as "special copy/equal" not "no copy/equal".
# But until there's other use-cases for that, just hot-wire the tests
# that would need to distinguish.)
push @no_copy, qw(List);
push @no_equal, qw(List);
push @no_query_jumble, qw(List);
push @special_read_write, qw(List);

# Nodes with custom copy/equal implementations are skipped from
# .funcs.c but need case statements in .switch.c.
my @custom_copy_equal;

# Similarly for custom read/write implementations.
my @custom_read_write;

# Similarly for custom query jumble implementation.
my @custom_query_jumble;

# Track node types with manually assigned NodeTag numbers.
my %manual_nodetag_number;

# This is a struct, so we can copy it by assignment.  Equal support is
# currently not required.
push @scalar_types, qw(QualCost);


## check that we have the expected number of files on the command line
die "wrong number of input files, expected:\n@all_input_files\ngot:\n@ARGV\n"
  if ($#ARGV != $#all_input_files);

## read input

my $next_input_file = 0;
foreach my $infile (@ARGV)
{
	my $in_struct;
	my $in_struct_lineno;
	my $subline;
	my $is_node_struct;
	my $supertype;
	my $supertype_field;

	my $node_attrs = '';
	my $node_attrs_lineno;
	my @my_fields;
	my %my_field_types;
	my %my_field_attrs;

	# open file with name from command line, which may have a path prefix
	open my $ifh, '<', $infile or die "could not open \"$infile\": $!";

	# now shorten filename for use below
	$infile =~ s!.*src/include/!!;

	# check it against next member of @all_input_files
	die "wrong input file ordering, expected @all_input_files\n"
	  if ($infile ne $all_input_files[$next_input_file]);
	$next_input_file++;

	my $raw_file_content = do { local $/; <$ifh> };

	# strip C comments, preserving newlines so we can count lines correctly
	my $file_content = '';
	while ($raw_file_content =~ m{^(.*?)(/\*.*?\*/)(.*)$}s)
	{
		$file_content .= $1;
		my $comment = $2;
		$raw_file_content = $3;
		$comment =~ tr/\n//cd;
		$file_content .= $comment;
	}
	$file_content .= $raw_file_content;

	my $lineno = 0;
	my $prevline = '';
	foreach my $line (split /\n/, $file_content)
	{
		# per-physical-line processing
		$lineno++;
		chomp $line;
		$line =~ s/\s*$//;
		next if $line eq '';
		next if $line =~ /^#(define|ifdef|endif)/;

		# within a struct, don't process until we have whole logical line
		if ($in_struct && $subline > 0)
		{
			if ($line =~ /;$/)
			{
				# found the end, re-attach any previous line(s)
				$line = $prevline . $line;
				$prevline = '';
			}
			elsif ($prevline eq ''
				&& $line =~ /^\s*pg_node_attr\(([\w(), ]*)\)$/)
			{
				# special case: node-attributes line doesn't end with semi
			}
			else
			{
				# set it aside for a moment
				$prevline .= $line . ' ';
				next;
			}
		}

		# we are analyzing a struct definition
		if ($in_struct)
		{
			$subline++;

			# first line should have opening brace
			if ($subline == 1)
			{
				$is_node_struct = 0;
				$supertype = undef;
				next if $line eq '{';
				die "$infile:$lineno: expected opening brace\n";
			}
			# second line could be node attributes
			elsif ($subline == 2
				&& $line =~ /^\s*pg_node_attr\(([\w(), ]*)\)$/)
			{
				$node_attrs = $1;
				$node_attrs_lineno = $lineno;
				# hack: don't count the line
				$subline--;
				next;
			}
			# next line should have node tag or supertype
			elsif ($subline == 2)
			{
				if ($line =~ /^\s*NodeTag\s+type;/)
				{
					$is_node_struct = 1;
					next;
				}
				elsif ($line =~ /\s*(\w+)\s+(\w+);/ and elem $1, @node_types)
				{
					$is_node_struct = 1;
					$supertype = $1;
					$supertype_field = $2;
					next;
				}
			}

			# end of struct
			if ($line =~ /^\}\s*(?:\Q$in_struct\E\s*)?;$/)
			{
				if ($is_node_struct)
				{
					# This is the end of a node struct definition.
					# Save everything we have collected.

					foreach my $attr (split /,\s*/, $node_attrs)
					{
						if ($attr eq 'abstract')
						{
							push @abstract_types, $in_struct;
						}
						elsif ($attr eq 'custom_copy_equal')
						{
							push @custom_copy_equal, $in_struct;
						}
						elsif ($attr eq 'custom_read_write')
						{
							push @custom_read_write, $in_struct;
						}
						elsif ($attr eq 'custom_query_jumble')
						{
							push @custom_query_jumble, $in_struct;
						}
						elsif ($attr eq 'no_copy')
						{
							push @no_copy, $in_struct;
						}
						elsif ($attr eq 'no_equal')
						{
							push @no_equal, $in_struct;
						}
						elsif ($attr eq 'no_copy_equal')
						{
							push @no_copy, $in_struct;
							push @no_equal, $in_struct;
						}
						elsif ($attr eq 'no_query_jumble')
						{
							push @no_query_jumble, $in_struct;
						}
						elsif ($attr eq 'no_read')
						{
							push @no_read, $in_struct;
						}
						elsif ($attr eq 'nodetag_only')
						{
							push @nodetag_only, $in_struct;
						}
						elsif ($attr eq 'special_read_write')
						{
							push @special_read_write, $in_struct;
						}
						elsif ($attr =~ /^nodetag_number\((\d+)\)$/)
						{
							$manual_nodetag_number{$in_struct} = $1;
						}
						else
						{
							die
							  "$infile:$node_attrs_lineno: unrecognized attribute \"$attr\"\n";
						}
					}

					# node name
					push @node_types, $in_struct;

					# field names, types, attributes
					my @f = @my_fields;
					my %ft = %my_field_types;
					my %fa = %my_field_attrs;

					# If there is a supertype, add those fields, too.
					if ($supertype)
					{
						my @superfields;
						foreach
						  my $sf (@{ $node_type_info{$supertype}->{fields} })
						{
							my $fn = "${supertype_field}.$sf";
							push @superfields, $fn;
							$ft{$fn} =
							  $node_type_info{$supertype}->{field_types}{$sf};
							if ($node_type_info{$supertype}
								->{field_attrs}{$sf})
							{
								# Copy any attributes, adjusting array_size field references
								my @newa = @{ $node_type_info{$supertype}
									  ->{field_attrs}{$sf} };
								foreach my $a (@newa)
								{
									$a =~
									  s/array_size\((\w+)\)/array_size(${supertype_field}.$1)/;
								}
								$fa{$fn} = \@newa;
							}
						}
						unshift @f, @superfields;
					}
					# save in global info structure
					$node_type_info{$in_struct}->{fields} = \@f;
					$node_type_info{$in_struct}->{field_types} = \%ft;
					$node_type_info{$in_struct}->{field_attrs} = \%fa;

					# Propagate nodetag_only marking from files to nodes
					push @nodetag_only, $in_struct
					  if (elem $infile, @nodetag_only_files);

					# Propagate some node attributes from supertypes
					if ($supertype)
					{
						push @no_copy, $in_struct
						  if elem $supertype, @no_copy;
						push @no_equal, $in_struct
						  if elem $supertype, @no_equal;
						push @no_read, $in_struct
						  if elem $supertype, @no_read;
						push @no_query_jumble, $in_struct
						  if elem $supertype, @no_query_jumble;
					}
				}

				# start new cycle
				$in_struct = undef;
				$node_attrs = '';
				@my_fields = ();
				%my_field_types = ();
				%my_field_attrs = ();
			}
			# normal struct field
			elsif ($line =~
				/^\s*(.+)\s*\b(\w+)(\[[\w\s+]+\])?\s*(?:pg_node_attr\(([\w(), ]*)\))?;/
			  )
			{
				if ($is_node_struct)
				{
					my $type = $1;
					my $name = $2;
					my $array_size = $3;
					my $attrs = $4;

					# strip "const"
					$type =~ s/^const\s*//;
					# strip trailing space
					$type =~ s/\s*$//;
					# strip space between type and "*" (pointer) */
					$type =~ s/\s+\*$/*/;
					# strip space between type and "**" (array of pointers) */
					$type =~ s/\s+\*\*$/**/;

					die
					  "$infile:$lineno: cannot parse data type in \"$line\"\n"
					  if $type eq '';

					my @attrs;
					if ($attrs)
					{
						@attrs = split /,\s*/, $attrs;
						foreach my $attr (@attrs)
						{
							if (   $attr !~ /^array_size\(\w+\)$/
								&& $attr !~ /^copy_as\(\w+\)$/
								&& $attr !~ /^read_as\(\w+\)$/
								&& !elem $attr,
								qw(copy_as_scalar
								custom_query_jumble
								equal_as_scalar
								equal_ignore
								equal_ignore_if_zero
								query_jumble_ignore
								query_jumble_location
								query_jumble_squash
								read_write_ignore
								write_only_relids
								write_only_nondefault_pathtarget
								write_only_req_outer))
							{
								die
								  "$infile:$lineno: unrecognized attribute \"$attr\"\n";
							}
						}
					}

					$type = $type . $array_size if $array_size;
					push @my_fields, $name;
					$my_field_types{$name} = $type;
					$my_field_attrs{$name} = \@attrs;
				}
			}
			# function pointer field
			elsif ($line =~
				/^\s*([\w\s*]+)\s*\(\*(\w+)\)\s*\((.*)\)\s*(?:pg_node_attr\(([\w(), ]*)\))?;/
			  )
			{
				if ($is_node_struct)
				{
					my $type = $1;
					my $name = $2;
					my $args = $3;
					my $attrs = $4;

					my @attrs;
					if ($attrs)
					{
						@attrs = split /,\s*/, $attrs;
						foreach my $attr (@attrs)
						{
							if (   $attr !~ /^copy_as\(\w+\)$/
								&& $attr !~ /^read_as\(\w+\)$/
								&& !elem $attr,
								qw(equal_ignore read_write_ignore))
							{
								die
								  "$infile:$lineno: unrecognized attribute \"$attr\"\n";
							}
						}
					}

					push @my_fields, $name;
					$my_field_types{$name} = 'function pointer';
					$my_field_attrs{$name} = \@attrs;
				}
			}
			else
			{
				# We're not too picky about what's outside structs,
				# but we'd better understand everything inside.
				die "$infile:$lineno: could not parse \"$line\"\n";
			}
		}
		# not in a struct
		else
		{
			# start of a struct?
			if ($line =~ /^(?:typedef )?struct (\w+)$/ && $1 ne 'Node')
			{
				$in_struct = $1;
				$in_struct_lineno = $lineno;
				$subline = 0;
			}
			# one node type typedef'ed directly from another
			elsif ($line =~ /^typedef (\w+) (\w+);$/ and elem $1, @node_types)
			{
				my $alias_of = $1;
				my $n = $2;

				# copy everything over
				push @node_types, $n;
				my @f = @{ $node_type_info{$alias_of}->{fields} };
				my %ft = %{ $node_type_info{$alias_of}->{field_types} };
				my %fa = %{ $node_type_info{$alias_of}->{field_attrs} };
				$node_type_info{$n}->{fields} = \@f;
				$node_type_info{$n}->{field_types} = \%ft;
				$node_type_info{$n}->{field_attrs} = \%fa;
			}
			# collect enum names
			elsif ($line =~ /^typedef enum (\w+)(\s*\/\*.*)?$/)
			{
				push @enum_types, $1;
			}
		}
	}

	if ($in_struct)
	{
		die
		  "$infile:$in_struct_lineno: could not find closing brace for struct \"$in_struct\"\n";
	}

	close $ifh;
}    # for each file


## write output

my $tmpext = ".tmp$$";

# opening boilerplate for output files
my $header_comment =
  '/*-------------------------------------------------------------------------
 *
 * %s
 *    Generated node infrastructure code
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * NOTES
 *  ******************************
 *  *** DO NOT EDIT THIS FILE! ***
 *  ******************************
 *
 *  It has been GENERATED by src/backend/nodes/gen_node_support.pl
 *
 *-------------------------------------------------------------------------
 */
';


# nodetags.h

push @output_files, 'nodetags.h';
open my $nt, '>', "$output_path/nodetags.h$tmpext"
  or die "$output_path/nodetags.h$tmpext: $!";

printf $nt $header_comment, 'nodetags.h';

my $tagno = 0;
foreach my $n (@node_types, @extra_tags)
{
	next if elem $n, @abstract_types;
	if (defined $manual_nodetag_number{$n})
	{
		# do not change $tagno
		print $nt "\tT_${n} = $manual_nodetag_number{$n},\n";
	}
	else
	{
		$tagno++;
		print $nt "\tT_${n} = $tagno,\n";
	}
}

close $nt;


# make #include lines necessary to pull in all the struct definitions
my $node_includes = '';
foreach my $infile (sort @ARGV)
{
	$infile =~ s!.*src/include/!!;
	$node_includes .= qq{#include "$infile"\n};
}


# copyfuncs.switch.c, equalfuncs.switch.c, outfuncs.switch.c,
# readfuncs.switch.c, nodemetadata.data.c
#
# Copy, equal, out and read support for node types is driven by the
# metadata arrays written to nodemetadata.data.c (see nodes/nodemetadata.h).
# Only node types with custom implementations get switch cases.

push @output_files, 'copyfuncs.switch.c';
open my $cfs, '>', "$output_path/copyfuncs.switch.c$tmpext" or die $!;
push @output_files, 'equalfuncs.switch.c';
open my $efs, '>', "$output_path/equalfuncs.switch.c$tmpext" or die $!;
push @output_files, 'outfuncs.switch.c';
open my $ofs, '>', "$output_path/outfuncs.switch.c$tmpext" or die $!;
push @output_files, 'readfuncs.switch.c';
open my $rfs, '>', "$output_path/readfuncs.switch.c$tmpext" or die $!;
push @output_files, 'nodemetadata.data.c';
open my $nmd, '>', "$output_path/nodemetadata.data.c$tmpext" or die $!;

printf $cfs $header_comment, 'copyfuncs.switch.c';
printf $efs $header_comment, 'equalfuncs.switch.c';
printf $ofs $header_comment, 'outfuncs.switch.c';
printf $rfs $header_comment, 'readfuncs.switch.c';
printf $nmd $header_comment, 'nodemetadata.data.c';

print $nmd $node_includes;

# Map scalar C types to the NodeFieldType used to process them.
my %scalar_nft = (
	bool => 'NFT_BOOL',
	char => 'NFT_CHAR',
	double => 'NFT_DOUBLE',
	Cardinality => 'NFT_DOUBLE',
	Cost => 'NFT_DOUBLE',
	Selectivity => 'NFT_DOUBLE',
	int => 'NFT_INT',
	int16 => 'NFT_INT',
	int32 => 'NFT_INT',
	AttrNumber => 'NFT_INT',
	StrategyNumber => 'NFT_INT',
	uint32 => 'NFT_UINT',
	BlockNumber => 'NFT_UINT',
	Index => 'NFT_UINT',
	SubTransactionId => 'NFT_UINT',
	int64 => 'NFT_INT64',
	uint64 => 'NFT_UINT64',
	AclMode => 'NFT_UINT64',
	Oid => 'NFT_OID',
	RelFileNumber => 'NFT_OID',
	long => 'NFT_LONG',
	QualCost => 'NFT_QUALCOST',
	ParseLoc => 'NFT_LOCATION',);

# NodeFieldTypes that outNode()/nodeRead() can handle as array elements
my @array_elem_rw_nft = qw(NFT_INT NFT_UINT NFT_OID NFT_BOOL);

# values allowed in copy_as() and read_as(); they all mean "zero"
my @zero_values = qw(0 NULL NIL false InvalidOid);

# index of each node type in NodeTypeInfos[]; 0 is reserved
my %type_index;
my @meta_types = (undef);
foreach my $n (@node_types)
{
	$type_index{$n} = scalar @meta_types;
	push @meta_types, $n;
}

# node tag numbers, computed the same way as for nodetags.h
my %tag_number;
my $max_tag = 0;
{
	my $t = 0;
	foreach my $n (@node_types, @extra_tags)
	{
		next if elem $n, @abstract_types;
		my $num;
		if (defined $manual_nodetag_number{$n})
		{
			$num = $manual_nodetag_number{$n};
		}
		else
		{
			$t++;
			$num = $t;
		}
		$tag_number{$n} = $num;
		$max_tag = $num if $num > $max_tag;
	}
}

# string pools, deduplicated
my %type_name_off;
my @type_name_pool;
my $type_name_len = 0;
my %field_name_off;
my @field_name_pool;
my $field_name_len = 0;

sub pool_add
{
	my ($map, $pool, $lenref, $s) = @_;
	return $map->{$s} if defined $map->{$s};
	$map->{$s} = $$lenref;
	push @$pool, $s;
	$$lenref += length($s) + 1;
	return $map->{$s};
}

my @type_rows;
my @field_rows;
my @size_checks;

foreach my $n (@node_types)
{
	my $abstract = elem $n, @abstract_types;
	my $tagonly = elem $n, @nodetag_only;
	my $struct_no_copy = (elem $n, @no_copy);
	my $struct_no_equal = (elem $n, @no_equal);
	my $no_read = (elem $n, @no_read);
	my $custom_ce = (elem $n, @custom_copy_equal);
	my $custom_rw = (elem $n, @custom_read_write);
	my $special_rw = (elem $n, @special_read_write);
	my $has_struct = defined $node_type_info{$n}->{fields} && $n ne 'List';

	my @tflags;
	push @tflags, 'NODETYPE_ABSTRACT' if $abstract;
	push @tflags, 'NODETYPE_NODETAG_ONLY' if $tagonly;
	push @tflags, 'NODETYPE_CUSTOM_COPY_EQUAL' if $custom_ce;
	push @tflags, 'NODETYPE_CUSTOM_READ_WRITE' if $custom_rw;
	push @tflags, 'NODETYPE_SPECIAL_READ_WRITE' if $special_rw;

	# does this type get each kind of support?
	my $do_copy = !$abstract && !$tagonly && !$struct_no_copy;
	my $do_equal = !$abstract && !$tagonly && !$struct_no_equal;
	my $do_write = !$abstract && !$tagonly
	  && !(elem $n, @no_read_write)
	  && !$special_rw;
	my $do_read = $do_write && !$no_read;
	push @tflags, 'NODETYPE_COPY' if $do_copy;
	push @tflags, 'NODETYPE_EQUAL' if $do_equal;
	push @tflags, 'NODETYPE_WRITE' if $do_write;
	push @tflags, 'NODETYPE_READ' if $do_read;

	# switch cases, only for custom implementations
	if (!$abstract && !$tagonly)
	{
		if ($custom_ce)
		{
			print $cfs "\t\tcase T_${n}:\n"
			  . "\t\t\tretval = _copy${n}(from);\n"
			  . "\t\t\tbreak;\n"
			  unless $struct_no_copy;
			print $efs "\t\tcase T_${n}:\n"
			  . "\t\t\tretval = _equal${n}(a, b);\n"
			  . "\t\t\tbreak;\n"
			  unless $struct_no_equal;
		}
		if ($custom_rw && $do_write)
		{
			print $ofs "\t\t\tcase T_${n}:\n"
			  . "\t\t\t\t_out${n}(str, obj);\n"
			  . "\t\t\t\tbreak;\n";
			print $rfs "\t\tcase T_${n}:\n"
			  . "\t\t\treturn (Node *) _read${n}(ctx);\n"
			  unless $no_read;
		}
	}

	# Field metadata is only needed for types that the generic code
	# processes.  Custom implementations skip the corresponding checks, as
	# before.
	my $gen_ce = ($do_copy || $do_equal) && !$custom_ce;
	my $gen_rw = $do_write && !$custom_rw;
	my $first_field = scalar @field_rows;
	my @fields = ($has_struct && ($gen_ce || $gen_rw))
	  ? @{ $node_type_info{$n}->{fields} } : ();
	my %field_pos;
	my %previous_fields;
	for (my $i = 0; $i < @fields; $i++)
	{
		$field_pos{ $fields[$i] } = $i;
	}

	foreach my $f (@fields)
	{
		my $t = $node_type_info{$n}->{field_types}{$f};
		my @a = @{ $node_type_info{$n}->{field_attrs}{$f} };

		my $copy = $gen_ce && $do_copy;
		my $equal = $gen_ce && $do_equal;
		my $write = $gen_rw;
		my $read = $gen_rw && !$no_read;
		my @flags;

		my $array_size_field;
		my $copy_as_field;
		my $read_as_field;
		my $read_write_ignore = 0;
		foreach my $a (@a)
		{
			if ($a =~ /^array_size\(([\w.]+)\)$/)
			{
				$array_size_field = $1;
			}
			elsif ($a =~ /^copy_as\(([\w.]+)\)$/)
			{
				$copy_as_field = $1;
			}
			elsif ($a =~ /^read_as\(([\w.]+)\)$/)
			{
				$read_as_field = $1;
			}
			elsif ($a eq 'copy_as_scalar')
			{
				push @flags, 'NODEFIELD_COPY_AS_SCALAR';
			}
			elsif ($a eq 'equal_as_scalar')
			{
				push @flags, 'NODEFIELD_EQUAL_AS_SCALAR';
			}
			elsif ($a eq 'equal_ignore')
			{
				$equal = 0;
			}
			elsif ($a eq 'equal_ignore_if_zero')
			{
				push @flags, 'NODEFIELD_EQUAL_IGNORE_IF_ZERO';
			}
			elsif ($a eq 'read_write_ignore')
			{
				$read_write_ignore = 1;
			}
		}

		# copy_as(): the new node is zeroed by makeNode(), so a zero value
		# just means "don't copy"
		if (defined $copy_as_field)
		{
			die "$n.$f: copy_as($copy_as_field) is not supported\n"
			  unless elem $copy_as_field, @zero_values;
			$copy = 0;
		}

		if ($read_write_ignore)
		{
			$write = 0;
			if ($read)
			{
				die "$n.$f must not be marked read_write_ignore\n"
				  unless defined $read_as_field;
			}
			$read = 0;
		}
		if (defined $read_as_field)
		{
			die "$n.$f: read_as($read_as_field) is not supported\n"
			  unless elem $read_as_field, @zero_values;
			push @flags, 'NODEFIELD_READ_AS_ZERO' if $read;
		}

		my $typeid;
		my $size = "sizeof(((const $n *) 0)->$f)";
		my $ce_ok = 1;          # copy/equal can handle this type
		my $rw_ok = 1;          # out/read can handle this type
		my $node_type;
		my $missing_size = 0;
		my $elem_size = 0;

		if ($t eq 'char*')
		{
			$typeid = 'NFT_STRING';
		}
		elsif ($t eq 'Bitmapset*' || $t eq 'Relids')
		{
			$typeid = 'NFT_BITMAPSET';
		}
		elsif (defined $scalar_nft{$t})
		{
			$typeid = $scalar_nft{$t};
			# location fields are never compared
			$equal = 0 if $t eq 'ParseLoc';
		}
		elsif (elem $t, @enum_types)
		{
			$typeid = 'NFT_ENUM';
			# All CoercionForm fields are treated as equal_ignore
			$equal = 0 if $t eq 'CoercionForm';
		}
		elsif (elem $t, @scalar_types)
		{
			$typeid = 'NFT_SCALAR';
			$rw_ok = 0;
		}
		# arrays of scalar types
		elsif ($t =~ /^(\w+)\*$/ and elem $1, @scalar_types)
		{
			my $tt = $1;
			$missing_size = 1 unless defined $array_size_field;
			$typeid = $scalar_nft{$tt} // 'NFT_SCALAR';
			$rw_ok = 0 unless elem $typeid, @array_elem_rw_nft;
			push @flags, 'NODEFIELD_ARRAY';
			$elem_size = "sizeof(*((const $n *) 0)->$f)";
		}
		elsif ($t eq 'function pointer')
		{
			$typeid = 'NFT_FUNCPTR';
			# We don't print these, and we can't read them either
			die "cannot read function pointer in struct \"$n\" field \"$f\"\n"
			  if $read;
			$write = 0;
		}
		elsif ($t eq 'RelOptInfo*' && elem 'write_only_relids', @a)
		{
			$typeid = 'NFT_PARENT_RELIDS';
			$node_type = 'RelOptInfo';
			$read = 0;
		}
		elsif ($t eq 'PathTarget*'
			&& elem 'write_only_nondefault_pathtarget', @a)
		{
			# array_size_field is abused to point at the parent field
			(my $f2 = $f) =~ s/pathtarget/parent/;
			die "$n.$f: field $f2 must precede $f\n"
			  unless $previous_fields{$f2};
			$array_size_field = $f2;
			$typeid = 'NFT_NONDEFAULT_PATHTARGET';
			$node_type = 'PathTarget';
			$read = 0;
		}
		elsif ($t eq 'ParamPathInfo*' && elem 'write_only_req_outer', @a)
		{
			$typeid = 'NFT_REQ_OUTER';
			$node_type = 'ParamPathInfo';
			$read = 0;
		}
		# node type
		elsif (($t =~ /^(\w+)\*$/ or $t =~ /^struct\s+(\w+)\*$/)
			and elem $1, @node_types)
		{
			$node_type = $1;
			$typeid = $type_index{$1};
		}
		# arrays of node pointers
		elsif (($t =~ /^(\w+)\*\*$/ or $t =~ /^struct\s+(\w+)\*\*$/)
			and elem($1, @node_types))
		{
			$missing_size = 1 unless defined $array_size_field;
			$node_type = $1;
			$typeid = $type_index{$1};
			push @flags, 'NODEFIELD_ARRAY';
			$elem_size = "sizeof(*((const $n *) 0)->$f)";
			$ce_ok = 0;
		}
		# array (inline)
		elsif ($t =~ /^(\w+)\[\w+\]$/)
		{
			my $tt = $1;
			$typeid = $scalar_nft{$tt} // 'NFT_SCALAR';
			push @flags, 'NODEFIELD_INLINE_ARRAY';
			$elem_size = "sizeof(((const $n *) 0)->${f}[0])";
			# out/read need a size and a known element type
			$rw_ok = 0
			  unless defined $array_size_field
			  && elem $typeid, @array_elem_rw_nft;
		}
		elsif ($t eq 'struct CustomPathMethods*')
		{
			$typeid = 'NFT_CUSTOM_PATH_METHODS';
		}
		elsif ($t eq 'struct CustomScanMethods*')
		{
			$typeid = 'NFT_CUSTOM_SCAN_METHODS';
		}
		else
		{
			# only an error if some support function needs the field
			$typeid = 'NFT_SCALAR';
			$ce_ok = 0;
			$rw_ok = 0;
		}

		if (defined $node_type && $node_type ne 'List')
		{
			die
			  "node type \"$node_type\" lacks copy support, which is required for struct \"$n\" field \"$f\"\n"
			  if (elem $node_type, @no_copy or elem $node_type, @nodetag_only)
			  and $copy
			  and !(elem 'NODEFIELD_COPY_AS_SCALAR', @flags);
			die
			  "node type \"$node_type\" lacks equal support, which is required for struct \"$n\" field \"$f\"\n"
			  if (elem $node_type, @no_equal or elem $node_type, @nodetag_only)
			  and $equal
			  and !(elem 'NODEFIELD_EQUAL_AS_SCALAR', @flags);
			die
			  "node type \"$node_type\" lacks write support, which is required for struct \"$n\" field \"$f\"\n"
			  if (elem $node_type, @no_read_write or elem $node_type, @nodetag_only)
			  and $write
			  and $typeid !~ /^NFT_/;
			die
			  "node type \"$node_type\" lacks read support, which is required for struct \"$n\" field \"$f\"\n"
			  if (elem $node_type, @no_read or elem $node_type, @nodetag_only)
			  and $read;
		}

		die "could not handle type \"$t\" in struct \"$n\" field \"$f\"\n"
		  if (!$ce_ok
			&& (($copy && !(elem 'NODEFIELD_COPY_AS_SCALAR', @flags))
				|| ($equal && !(elem 'NODEFIELD_EQUAL_AS_SCALAR', @flags))))
		  || (!$rw_ok && ($write || $read));

		die "no array size defined for $n.$f of type $t\n"
		  if $missing_size && ($copy || $equal || $write || $read);

		my $array_size_pos = -1;
		if (defined $array_size_field)
		{
			# insist that we copy, compare or read the array size first!
			die
			  "array size field $array_size_field for field $n.$f must precede $f\n"
			  if !$previous_fields{$array_size_field}
			  && ($copy || $equal || $read);
			die "array size field $array_size_field for field $n.$f does not exist\n"
			  unless defined $field_pos{$array_size_field};
			$array_size_pos = $field_pos{$array_size_field};
			push @flags, 'NODEFIELD_ARRAY_SIZE_LIST'
			  if $node_type_info{$n}->{field_types}{$array_size_field} eq
			  'List*';
		}

		unshift @flags, 'NODEFIELD_READ' if $read;
		unshift @flags, 'NODEFIELD_WRITE' if $write;
		unshift @flags, 'NODEFIELD_EQUAL' if $equal;
		unshift @flags, 'NODEFIELD_COPY' if $copy;

		my $name_off =
		  pool_add(\%field_name_off, \@field_name_pool, \$field_name_len,
			$f);
		die "$n.$f: array size field index $array_size_pos does not fit in int8\n"
		  if $array_size_pos > 127;
		push @field_rows,
			"\t{$name_off, offsetof($n, $f), $size, $typeid, "
		  . (@flags ? join(' | ', @flags) : '0')
		  . ", $elem_size, $array_size_pos},\t/* $n.$f */\n";

		$previous_fields{$f} = 1;
	}

	my $num_fields = scalar(@field_rows) - $first_field;
	my $tag = ($abstract || !defined $tag_number{$n}) ? 'T_Invalid' : "T_$n";
	my $tsize = $has_struct && !$abstract && !$tagonly ? "sizeof($n)" : '0';
	push @size_checks, $n if $tsize ne '0';
	my $name_off =
	  pool_add(\%type_name_off, \@type_name_pool, \$type_name_len, $n);
	push @type_rows,
		"\t{$tag, $name_off, $tsize, $first_field, $num_fields, "
	  . (@tflags ? join(' | ', @tflags) : '0')
	  . "},\t/* $n */\n";
}

die "too many node fields\n" if scalar(@field_rows) > 65535;
die "too many node types\n" if scalar(@meta_types) > 32767;
die "node type name pool too large\n" if $type_name_len > 65535;
die "node field name pool too large\n" if $field_name_len > 65535;

# readable types, sorted by upper-case name for binary search
my @by_name;
{
	my %seen;
	foreach my $n (@node_types)
	{
		next if elem $n, @abstract_types;
		next if elem $n, @nodetag_only;
		next if elem $n, @no_read_write;
		next if elem $n, @special_read_write;
		next if elem $n, @no_read;
		my $N = uc $n;
		die "node types \"$seen{$N}\" and \"$n\" differ only in case\n"
		  if defined $seen{$N};
		$seen{$N} = $n;
		push @by_name, $n;
	}
	@by_name = sort { uc($a) cmp uc($b) } @by_name;
}

sub print_pool
{
	my ($fh, $name, $pool, $len) = @_;

	# Some compilers (MSVC) limit the total length of a string literal
	die "$name string pool is too large\n" if $len > 65535;

	print $fh "\nconst char $name\[\] =\n";
	for (my $i = 0; $i < @$pool; $i++)
	{
		# the final string's terminator comes from the literal itself
		my $term = ($i < $#$pool) ? '\0' : '';
		print $fh "\t\"$pool->[$i]$term\""
		  . ($i < $#$pool ? "\n" : ";\n");
	}
}

print_pool($nmd, 'NodeTypeNames', \@type_name_pool, $type_name_len);
print_pool($nmd, 'NodeFieldNames', \@field_name_pool, $field_name_len);

print $nmd "\n";
foreach my $n (@size_checks)
{
	print $nmd
	  "StaticAssertDecl(sizeof($n) <= PG_UINT16_MAX, \"$n is too large for NodeTypeInfo\");\n";
}

print $nmd "\nconst NodeTypeInfo NodeTypeInfos[] = {\n";
print $nmd "\t{T_Invalid, 0, 0, 0, 0, 0},\n";
print $nmd $_ foreach @type_rows;
print $nmd "};\n";
print $nmd "\nconst int NumNodeTypeInfos = lengthof(NodeTypeInfos);\n";

print $nmd "\nconst NodeFieldInfo NodeFieldInfos[] = {\n";
print $nmd $_ foreach @field_rows;
print $nmd "\t{0, 0, 0, 0, 0, 0, -1}\n";
print $nmd "};\n";

my @tag_map = (0) x ($max_tag + 1);
foreach my $n (@node_types)
{
	next unless defined $tag_number{$n};
	$tag_map[ $tag_number{$n} ] = $type_index{$n};
}
print $nmd "\nconst uint16 NodeTagToTypeInfo[] = {\n";
for (my $i = 0; $i <= $max_tag; $i++)
{
	print $nmd "\t$tag_map[$i],\n";
}
print $nmd "};\n";
print $nmd
  "\nconst int NumNodeTagToTypeInfo = lengthof(NodeTagToTypeInfo);\n";

print $nmd "\nconst uint16 NodeTypeInfosByName[] = {\n";
foreach my $n (@by_name)
{
	print $nmd "\t$type_index{$n},\t/* $n */\n";
}
print $nmd "};\n";
print $nmd
  "\nconst int NumNodeTypeInfosByName = lengthof(NodeTypeInfosByName);\n";

close $cfs;
close $efs;
close $ofs;
close $rfs;
close $nmd;


# queryjumblefuncs.c

push @output_files, 'queryjumblefuncs.funcs.c';
open my $jff, '>', "$output_path/queryjumblefuncs.funcs.c$tmpext" or die $!;
push @output_files, 'queryjumblefuncs.switch.c';
open my $jfs, '>', "$output_path/queryjumblefuncs.switch.c$tmpext" or die $!;

printf $jff $header_comment, 'queryjumblefuncs.funcs.c';
printf $jfs $header_comment, 'queryjumblefuncs.switch.c';

print $jff $node_includes;

foreach my $n (@node_types)
{
	next if elem $n, @abstract_types;
	next if elem $n, @nodetag_only;
	my $struct_no_query_jumble = (elem $n, @no_query_jumble);

	print $jfs "\t\t\tcase T_${n}:\n"
	  . "\t\t\t\t_jumble${n}(jstate, expr);\n"
	  . "\t\t\t\tbreak;\n"
	  unless $struct_no_query_jumble;

	next if elem $n, @custom_query_jumble;

	print $jff "
static void
_jumble${n}(JumbleState *jstate, Node *node)
{
\t${n} *expr = (${n} *) node;\n
" unless $struct_no_query_jumble;

	# print instructions for each field
	foreach my $f (@{ $node_type_info{$n}->{fields} })
	{
		my $t = $node_type_info{$n}->{field_types}{$f};
		my @a = @{ $node_type_info{$n}->{field_attrs}{$f} };
		my $query_jumble_ignore = $struct_no_query_jumble;
		my $query_jumble_custom = 0;
		my $query_jumble_location = 0;
		my $query_jumble_squash = 0;

		# extract per-field attributes
		foreach my $a (@a)
		{
			if ($a eq 'custom_query_jumble')
			{
				$query_jumble_custom = 1;
			}
			if ($a eq 'query_jumble_ignore')
			{
				$query_jumble_ignore = 1;
			}
			elsif ($a eq 'query_jumble_location')
			{
				$query_jumble_location = 1;
			}
			elsif ($a eq 'query_jumble_squash')
			{
				$query_jumble_squash = 1;
			}
		}

		if ($query_jumble_custom)
		{
			# Custom function that applies to one field of a node.
			print $jff "\tJUMBLE_CUSTOM($n, $f);\n"
			  unless $query_jumble_ignore;
		}
		elsif (($t =~ /^(\w+)\*$/ or $t =~ /^struct\s+(\w+)\*$/)
			and elem $1, @node_types)
		{
			# Node type.  Squash constants if requested.
			if ($query_jumble_squash)
			{
				print $jff "\tJUMBLE_ELEMENTS($f, node);\n"
				  unless $query_jumble_ignore;
			}
			else
			{
				print $jff "\tJUMBLE_NODE($f);\n"
				  unless $query_jumble_ignore;
			}
		}
		elsif ($t eq 'ParseLoc')
		{
			# Track the node's location only if directly requested.
			if ($query_jumble_location)
			{
				print $jff "\tJUMBLE_LOCATION($f);\n"
				  unless $query_jumble_ignore;
			}
		}
		elsif ($t eq 'char*')
		{
			print $jff "\tJUMBLE_STRING($f);\n"
			  unless $query_jumble_ignore;
		}
		else
		{
			print $jff "\tJUMBLE_FIELD($f);\n"
			  unless $query_jumble_ignore;
		}
	}

	# Some nodes have no attributes like CheckPointStmt,
	# so tweak things for empty contents.
	if (scalar(@{ $node_type_info{$n}->{fields} }) == 0)
	{
		print $jff "\t(void) expr;\n"
		  unless $struct_no_query_jumble;
	}

	print $jff "}
" unless $struct_no_query_jumble;
}

close $jff;
close $jfs;

# now rename the temporary files to their final names
foreach my $file (@output_files)
{
	Catalog::RenameTempFile("$output_path/$file", $tmpext);
}


# Automatically clean up any temp files if the script fails.
END
{
	# take care not to change the script's exit value
	my $exit_code = $?;

	if ($exit_code != 0)
	{
		foreach my $file (@output_files)
		{
			unlink("$output_path/$file$tmpext");
		}
	}

	$? = $exit_code;
}
