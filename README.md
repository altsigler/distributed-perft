# Perft tools included in the project
The perft, which stands for performance test, is a debugging and testing
tool for chess programming. The perft counts all possible moves from 
a specified position to specified number of plies. 

This project focuses only on counting the chess moves. This project is not 
a chess engine.

There are three perft tools included in the project.  
mcperft - Distributed Multi Core Perft Application.  
scperft - Single core perft with position caching.  
perft - Single core perft without position caching.  

To compile these tools run the "make" command in the root directory of the project.
The executables mcperft, scperft, and perft are generated in the root directory optimized for the hardware
features supported by the PC on which the code is compiled.

The make file also supports an installexe target which generates binary files for AMD-zen4 and generic 
x86 that supports BMI, BMI2, AVX, AVX2, and SSE4. The generic executable runs on most modern PCs, but is 
generally slower than the executable generated with "-march=native" compile flag. 
The AMD-zen4 executable runs only on the AMD processors in the zen4 family. 
The executables are stored in the /bin directory.

The make file also supports the "clean" option. The "make clean" deletes all generated object files and 
also deletes the board-db directory. Therefore if you have generated position database or count results that 
you wish to keep then move these files out of the board-db directory before running make clean.

Invoking the mcperft, scperft, or perft with an invalid command option, such as a '?', prints out the usage
directions for these commands.

The mcperft command is described later in this document. The only option that is not discussed is 
"./mcperft generate-fen". This option generates a text file for each ply containing the positions in FEN 
format for that ply. This command is used mainly for debugging the mcperft application. Running this command
on a depth 9, 10 or 11 database takes a very long time and a lot of disk space. The FEN files are created
in the board-db directory.

The "perft" command is used for testing the move selection logic without using position caching.
Invoking this command without any parameters runs several canned tests.

The "scperft" command is used for testing move selection logic with position caching. Additionally, invoking
the "scperft" command without any arguments invokes a very limited UCI interface which is intended for interacting
with perft performance measurement utilities. The following UCI commands are supported:

quit - Exit UCI mode.  
uci - Display program name and author.  
isready - Print out "  readyok"  
go perft &lt;n&gt; - Performs perft operation of specified depth and displays result.   
               Example Usage: go perft 7  
position fen &lt;fen&gt; - Sets start position to specified FEN. Note that the FEN is not in quotes.   
                     Example usage: position fen 6k1/1p3ppp/p3p3/3p4/1P6/P6P/1P3PP1/6K1 w - - 0 1   
setoption name CacheEnable value 1 - Enable position caching, which is the default.  
setoption name CacheEnable value 0 - Disable position caching.  

# Distributed Perft 

The Distributed Perft is intended to count the number of possible positions
at ply 15 from the standard starting position on an x86 machine.

The Distributed Perft is a perft engine. It is not a chess playing program
and it is not a move generator. Although the Distributed Perft incorporates a move 
generator, the performance results obtained for move counting are billions 
of positions per second while move generation is only in the hundreds of millions 
positions per second.

The mcperft program, which is the multi-core distributed perft implementation,
distributes the move counting to all cores on the same machine
and also can distribute move counting to multiple machines. 

In addition to the mcperft application, this project includes a 
very fast single core "scperft" move counter. 
The single core move counting functionality is used by the mcperft when 
distributing work to multiple cores.

## Distributed Perft Architecture and Usage
The distributed move counting operation is divided into four stages. 
Generate a database of unique positions, create workload files for one or more 
machines, perform a single-core perft computation on each workload, 
and aggregate all workloads into the final perft result. 
Below chapters describe each stage in more detail.

Note that the chess position in the workload file are referred to as 
"workloads" in this document.

Each stage can be invoked independently by passing an argument to the "mcperft"
application. If the mcperft application is invoked without any arguments then
it automatically generates a position tree of depth 7 for the standard starting position, 
creates one workload file for "perft 10", computes the single-core "perft 3" for every workload, 
and aggregates results into the final "perft 10" position count. In order 
to run the complete test, the computer must have at least 16GB of DRAM.

### Generate a database of unique positions
The first stage generates a database of unique positions up to ply 7, 8, 9, 10, or 11.
The depth of the position database is limited by how much DRAM and disk space is available on the 
computer generating the positions. The required DRAM is 16GB for ply 7, 8 and 9 databases.
Ply 10 and 11 position databases have only been tested with 128GB DRAM, but 64GB should be sufficient. 
The required disk space is 1TiB for ply 7 and 8 database, 4TiB for ply 9 database,
16TiB for ply 10, and 120TiB for ply 11.

The above scaling factors are only applicable to the default starting position. The mcperft program
can be used to compute perft values for any position, but the position database is
significantly bigger for middle game positions because there are a lot more moves available in 
the middle game positions at ply 1 than the 20 moves in the standard starting position.

The reason for generating a database of unique positions, is to greatly reduce the 
number of computations needed for the perft count. The duplicate positions 
start showing up at ply 3, where about 40 percent of the positions are duplicate.
The duplicate percentage goes up with every ply after that to about 72 percent
at ply 11 and higher plies. This means that the number of positions we need to compute drops 
in more than half for plies 3 through 11, which is a big savings in computation time.

The position database are just a list of files in the board-db/position_db directory.
For each ply there is a binary position file and a binary move file. For instance the 
ply_0_positions file contains just the starting position, and is 41 bytes long. 
The ply_0_moves contains 20 legal moves from the standard starting position and is 120
bytes, with each move taking up 6 bytes. This continues until ply_11_positions file,
which is 29,772,919,899,189 bytes, or about 28TiB.

The database creation takes anywhere from a few minutes for depth 7, to one week for depth 11.
The database creation time also greatly depends on the disk speed. The NVMe storage is the 
fastest, and is the preferred media for depth 7 to 9. For this project I created a RAID0 
disk array of 8 24T disks attach via a 40G Thunderbolt port and managed using Linux mdadm tools.
The RAID0 array of 8 disks reads and writes about 8 times faster than a single HDD, and it 
still took me about one week to create the depth 11 database. The depth 10 database was created in about
10 hours. The RAID0 disk array is fast enough so that on my test platform the primary bottleneck 
is CPU and DRAM as opposed to disk access. 

The required disk space for creating the database is about two times larger than the 
final database size. This is because we need to create temporary files that are eventually 
sorted and converted into position database without any duplicate positions. 

The file system type for locally attached storage should be XFS. The XFS is required 
for depth 11 database because the position file is larger that 16TiB maximum file size 
supported by the ext4 file system. The ext4 may be used for smaller databases.

The code can also run over NFS, but the disk storage requirement is even bigger, at about 
three or four times the database size. This is because when running on NFS the mcperft 
application doesn't support file trimming while converting temporary files to the final 
position database.

The database only needs to be created one time. Subsequent commands to generate 
workloads for different perft depths and to trigger perft computation can be 
done using the same database. Changing the starting position obviously requires 
creating a new database.

It is best to keep the database outside of the working directory, and simply set up 
a symbolic link to it from the board-db subdirectory. This avoids accidental deletion
of the database, such as when running "make clean", which deletes the board-db subdirectory.

If the database is lost over the days, weeks or months while perft computation is taking place 
then it can be regenerated. The regenerated database 
of the same depth is guaranteed to be identical every time.

The final point about the position database depth is that it is not the same as the
perft computation depth. Any of the database sizes 7, 8, 9, 10, or 11 can be used to
compute any perft depth from "perft 1" to "perft 15". The database depth simply controls 
how deep the single core perft search for each workload needs to be. For example for "perft 10" with 
database of depth 7, the single core search is depth 3, while with position 
database of depth 8 the single core search is depth 2.

I recommend experimenting with smaller databases before trying to create depth 11 database. 
For example to create depth 8 database for the standard starting position use the command:

./mcperft create-db 8  

To create a database for non-default starting position specify the position in FEN format 
in quotes. For example:

./mcperft create-db 7 "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"  

The mcperft application prints out status for each depth level indicating the number of unique 
and duplicate positions, as well as the time it took to create the database for that depth.
For larger databases, which take more than one minute to create, the mcperft prints out a status
message every 60 seconds indicating which phase of the database creation it is working on, 
and the percentage completion value for that phase.

The position database is created in three phases. 
First, generate positions for the current ply and presort them into block files. These files are stored in board-db directory.
Second, merge the presorted position files into the positions database file while removing duplicate position and creating and presorting move files.
Third, merge the presorted move files into the final sorted move file.

The database creation can NOT handle interruptions such as power failures or ctrl-C to the mcperft application.
If the database creation is interrupted then it needs to be restarted from the beginning. 
It may be wise to connect the PC and disk array to a UPS while creating the database, so that at least short power
disruptions don't interrupt the database creation.

### Generate the workload files
The second stage generates one or more workload files which can be used to distribute the work of 
counting moves to multiple computers. In this stage is also when the perft depth is specified.
The workload file generation is done using the "./mcperft count-setup &lt;depth&gt; [split]" command. 
For example, to split the workload into 10 parts for "perft 13" use the command "./mcperft count-setup 13 10".

The workload files are named "workload_1" to "workload_10" and reside in the board-db/workload-files directory. If the number 
of workload files is omitted then only one file "workload_1" is generated. The workload file names must not be
modified. The mcperft relies on this file naming convention. 

The workload files are binary files, so are not user readable. The file contains a record that describes things 
such as search depth, the number of workloads, and which part of the overall workload this particular file covers.
The workload file doesn't contain any positions. The move counting machine must have access to the position
database in order to know which positions to count. When using large position database the typical use case is 
to mount the directory containing the position database via NFS on the move counting machine.

This project doesn't include any tools to distribute the workload files to different computers. 
For testing distributed move counting, the workload_n files can be copied manually to other computers. 
The workload files must be placed in the board-db/workload-files directory on the move counting machines
in order for the ./mcperft application to use them.

In a special case when the requested perft depth is less than or equal to the position database ply depth then only one workload file
"workload_1" is generated. The workload cannot be split up for the small perft depths. In the above example 
depths 1 through 8 cannot be split up into multiple workload files. 

Please be aware that the "./mcperft count-setup" command automatically deletes and re-creates the "board-db/workload-files
and "board-db/result-files" directories. The "result-files" is where the move counting results are kept. It is prudent to move result
files that you want to keep away from the working directory where the "./mcperft" is running.

Even if you plan to use a single machine to count moves, it may still be prudent to split up the work into multiple
workload files. When a counting is done on a workload file, the results file can be moved to a different disk for 
safe keeping. This is particularly important for RAID0 arrays, since a failure of a single disk in the array invalidates
the whole RAID0 partition. It would be frustrating to lose all data after several months of work.

### Perform move counting on each workload.
The third stage is to perform move counting for each position in all the workload files. The move counting is done using
the "./mcperft count [workload-file]" command. If the workload-file is omitted then the "workload_1" file is used.
The mcperft expects to find the workload file in the board-db/workload-files directory and expects to put result files
into board-db/result-files directory. Therefore when starting the ./mcperft application on different computers make sure 
to create the board-db/result-files and board-db/workload-files directory and copy the workload_n files into the 
workload-files directory. 

While the move counting is in progress the mcperft prints a message once per minute indicating how many workloads have been 
processed and some performance information. This information can be used to estimate when the move counting will finish.
While counting moves, the mcperft updates the board-db/result-files/temp_result file every few minutes with the counted positions.
If the counting is interrupted with CTRL-C or due to power loss then the "./mcperft count" automatically restarts from 
the last checkpointed position. For counts that expect to take days, the user can set up scripts to automatically restart 
the count if the computer reboots.

When the count is finished the mcperft generates a board-db/result-files/result_n file, where the 'n' corresponds to the 
workload file number.

The "./mcperft count" command uses every existing core on the computer to run the move counting algorithm. 

The single-core move counting algorithm is fast. There are two stand-alone executables called "perft" and "scperft" 
which link with the same move counting code and can be used to experiment with the move counting algorithm. These
applications are described in the chapter "Other tools included in the project"

The move counting code incorporates the following features:
#### Bit Boards
The chessboard is represented as twelve 8-byte integers. Each integer contains a bit mask for one piece type of 
one color. For example all white pawns are represented by one integer with 8 bits set to one in the initial starting position.
The bit position corresponds to the location of the piece on the board. 

The bit board representation enable very fast board modifications to reflect moves. For moves which don't involve capture,
castle, or promotion a single xor operation is to modify the board to reflect the new position. 

The bit board representation enables very fast move counting for pawns. For example to find which pawns can move 
forward one square the pawn piece mask can be shifted 8 bits to the left and anded with the bit mask of all existing pieces.

Other operations, such as counting moves for bishops, rooks, and queens are made simple and fast with bit boards.

#### PEXT 
The pext is an x86 instruction that extracts all bits from a masked 64 bit integer and creates a key that can be used to access 
a lookup table. 

The use of the PEXT instruction is the main reason this code only runs on the x86 CPU. 

The pext instruction is used for counting moves for bishops, rooks, and queens. 
The pext instruction is also used for testing which opponent bishops, rooks and queens can attack the mover king.

#### BMI, POPCNT 
The move counting code makes use of x86 bit manipulation instructions to perform various bit operations. 
These instructions are faster than performing similar operations using logic shifts, ands, ors, and xors.

The following instructions are used directly by the code via the Intel intrinsic functions:
tzcnt, popcount, blsr, blsi.

#### Ultimate Ply Bulk Move Counting
When counting moves at the deepest ply, it is not necessary to figure out what each of the moves are,
but only to know how many moves each piece can make.
Simply counting moves is much faster than figuring out the exact source an destination of each move.
For example for bishops, rooks, and queens the pext instruction can be used to lookup up a valid move 
bitmask and popcnt can be used to compute the number of bits in that mask, which corresponds to the 
number of moves. 
Bulk counting moves for pawns is particularly efficient because all pawns can be handled concurrently.

The Bulk move counting feature is essential to fast move counting.

#### Penultimate Ply Move Count Reuse
To understand this feature do a "perft 2" on the standard starting position and examine how many 
moves are available from each move in the standard starting position. You will see that the move count is
20 for every move. What this means is that no matter what move white makes, black always has the same 
number of moves that it can make on its turn. 

If you repeat the same "perft 2" test with the kiwipete position then you will see that black can make 43 
moves in response to many of the moves that white makes. Also sometimes black can make 42 or 44 moves, while 
at other times the black move count is less predictable. 

The idea of this feature is to avoid recomputing the move count for moves that don't impact what moves the
opponent can make. Additionally if the move affects only opponent's pawns then it is sometimes 
possible to predict by how much to adjust the "default" move count. 

The first step this feature takes is to compute the "default" move count by making a NULL move at the 
penultimate ply. For example if the test is "perft 7" then the NULL move is made at ply 6. The NULL
move is a move where the algorithm computes how many moves the opponent can make if the mover doesn't move
any pieces. 

The next steps are to figure out which moves the mover can make that don't affect the number of moves the 
opponent can make or if the opponents pawn is affected then adjust the default move count by the 
number of moves affecting the pawn.

This feature is very effective at improving performance for perft computation from the standard starting position
and for end games. For complicated middle game positions the impact of this feature is smaller, but 
it appears to improve move counting speed for most positions.

#### Position Caching
During perft computation duplicate positions start occurring primarily in ply three. This means that a single core deep
search of four plies or deeper could potentially benefit from caching duplicate positions. However, it turns out
that building up a position cache is too much overhead when the single core search is only four plies deep. The performance
benefits of position caching only start appearing at depth five.

This means that position caching doesn't benefit perft 15 computation with database depth of 11 plies because 
the single core search is only depth 4. 

However, if we ever attempt to compute perft 16, or if we use shallower database depth then position caching 
can significantly improve position counting performance. 

The position caching is only supported up to ply 4, so even when the deep search is 7 or 8 plies deep, the
position cache is only generated up to ply 4.

The stand-alone application scperft supports position caching and can be used to experiment with this feature.

#### Intel C Compiler
The distributed perft application is written in C23 with GNU extensions. The code has been tested with gcc, clang, and
the Intel C compiler. The best performance is achieved with Intel C, followed by clang. The gcc shows the worst 
performance. 

As an example, the "perft 7" computation on 5GHZ machine performs as follows on the three different compilers:

- 512ms - icx 2026.2.1  
- 558ms - clang 21.1.8  
- 699ms - gcc 15.2.0  

The perft is a stand-alone application that uses all the move counting features described above except position caching.
The compilation flags affecting performance are "-march=native -O3".

The Intel C compiler (icx) is based on clang, so it benefits from the performance advantages that clang has over gcc.
Most of the functions in the move counting code path are defined with the attribute "always_inline". 
During code development I observed that clang seems to do a better job than gcc with optimization when all functions are
in-lined. 

The reason for in-lining most functions is to remove the function call overhead and also to leverage the C compiler
optimization when in-lined function parameters are defined as compile-time constants. 
For example an "if (whose_move == WHITE)" statement
inside an in-lined function is optimized out when the in-lined function is called with whose_move parameter set to 
WHITE at compile time. This optimization feature is somewhat analogous to function templates in C++ and is used
extensively in the code allowing the same function to be reused very efficiently in different places with 
different compile time parameters.

### Aggregate Results
The fourth stage is to aggregate all results in the broad-db/result-files into the final perft result.
The mcperft reads all "result_n" files in the result-files directory, and in conjunction with the position database 
generated in stage one, computes the final perft count for the perft depth set up in stage two.

This project doesn't provide any automation for gathering result_n files from different computers that performed the move counting, 
so this needs to be done manually for testing. The mcperft does perform checks to make sure that all the result files 
are present, but it is largely up to the user to make sure that the database and result files match and all result 
files are present in the board-db/result-files directory.

The move count aggregation requires non consecutive file read access. 
To understand why this is needed consider how the aggregation algorithm works. 
First, the move count results obtained in the previous phase are combined into a single file. 
For ply 11, there are 726,168,778,029 unique positions, and each position generates an 8-byte count, for 
a total file size of approximately 5.2TiB. The aggregation algorithm looks at every position in ply 10, 
finds the moves associated with that position, than iterates through every move, and finds the move 
count in ply 11 that corresponds to the move. The ply 10 position file access and ply 10 move file access 
are sequential, so don't cause any performance issues. However the ply 11 move count file access is not sequential 
because about 70% of the moves are duplicate. 

Luckily the accesses to the aggregated move count file are not completely random, but are clustered. This is because
30% of the moves are unique, and are stored consecutively in the ply 11 move count files. Also since ply 10 
positions are sorted, the adjacent positions tend to be similar, which also often result in ply 11 positions that 
are close to each other. Nevertheless, there are a lot of accesses to the ply 11 move count file that 
are not cached in DRAM, and require non sequential access from disk. Consider that with 128GB DRAM machine
only about 2% of the 5.2TiB move count file can be in cache at the same time, so there are a lot of non consecutive
disk accesses during move aggregation.

There are two mechanisms to combat the performance issues associated with non consecutive access. 
First, instead of using 8-byte counters when aggregating move count results, the code uses 4-byte counters
when creating the aggregated move count file. The 4-byte counters are sufficient for perft 15 on standard 
starting position because the per-position move count depth is only 4, for which the move count fits into 4 bytes.
If the mcperft detects that a move count entry doesn't fit into 4 bytes then it prints an error message
and terminates. If you see this error then you need to modify the mcperft_defs.h file and comment out
the "#define USE_4_BYTE_COUNTERS". After recompiling, the aggregation will use 8-byte counters. Note that
there is no need to re-run the move counts for all the workload files. The move counts in the result 
files are already 8 bytes. Using the 4-byte counters reduces the aggregated move count file to 2.6TiB, 
which allows a larger percentage of the file to fit into DRAM.

The second mechanism to improve performance is the ability to use the NVMe disk for storing the 
aggregated move count file. If you have an NVMe disk with about 3TiB of free space then the location
of the work directory can be specified on the move aggregation command. 
For example "./mcperft aggregate /mnt/nvmexfs". The NVMe disk is much faster at performing non-consecutive
file accesses than HDD since there is no physical drive head that needs to move to different locations on the disk.
When I computed perft 15, I used a 4T NVMe disk with XFS file system to perform the aggregation step. 
If you are using the same RAID0 array where the position database is located then the aggregation is likely to take 
a day or two versus a couple of hours with NVMe disk.


