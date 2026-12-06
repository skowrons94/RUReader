// WebDAQ coincidence files (.wdqc), written by its Coincidences page:
//
//   run_<N>_coinc.wdqc, run_<N>_coinc_0001.wdqc, ...  (one per part)
//
//   line 1   WDQC1
//   line 2   one line of JSON: boards [{index, id, name, dpp, vendor}], gates,
//            offsets_ns {"board:channel": ns}, calibrations, run, part, ...
//   then     32-byte little-endian records, one per hit:
//
//            0  uint64  event         8  int64   time_ps     16 float32 energy_kev
//            20 uint16  energy        22 uint16  energy_short 24 uint16 gates
//            26 uint8   board index   27 uint8   channel      28 uint8  flags
//            29 3 bytes zero
//
//   flags: bit 0 pile-up, bit 1 saturated, bit 2 the board lost triggers.
//
// Every part has a full header of its own; a change of gates, offsets or
// calibrations during the run starts a new part. The reference reader is
// read_coincidence_file in WebDAQ's server/app/services/coincidence_file.py.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

#include <TNamed.h>

#include "Json.h"
#include "RUReader.h"

namespace {

  const char     kMagic[]      = "WDQC1";
  const uint64_t kRecordBytes  = 32;
  const uint8_t  kFlagPileUp   = 0x01;
  const uint8_t  kFlagSatu     = 0x02;
  const uint8_t  kFlagLost     = 0x04;

  uint64_t Le64( const unsigned char* p )
  {
    uint64_t v = 0;
    for( int k = 7; k >= 0; --k ) v = ( v << 8 ) | p[k];
    return v;
  }

  uint32_t Le32( const unsigned char* p )
  {
    return static_cast<uint32_t>( p[0] ) | static_cast<uint32_t>( p[1] ) << 8 |
           static_cast<uint32_t>( p[2] ) << 16 | static_cast<uint32_t>( p[3] ) << 24;
  }

  uint16_t Le16( const unsigned char* p )
  {
    return static_cast<uint16_t>( p[0] | p[1] << 8 );
  }

  std::string StripSpace( const std::string& text )
  {
    const size_t first = text.find_first_not_of( " \t\r\n\f\v" );
    if( first == std::string::npos ) return "";
    const size_t last = text.find_last_not_of( " \t\r\n\f\v" );
    return text.substr( first, last - first + 1 );
  }

  // "2026-12-06T11:53:56+01:00" (Python's isoformat) to epoch seconds.
  bool IsoToEpoch( const std::string& text, long long& epoch )
  {
    int y, mo, d, h, mi, s, n = 0;
    if( std::sscanf( text.c_str( ), "%d-%d-%dT%d:%d:%d%n", &y, &mo, &d, &h, &mi, &s, &n ) != 6 )
      return false;
    size_t pos = static_cast<size_t>( n );
    if( pos < text.size( ) && text[pos] == '.' )            // fraction of a second
      while( ++pos < text.size( ) && std::isdigit( static_cast<unsigned char>( text[pos] ) ) ) {}

    long offset = 0;
    if( pos < text.size( ) && ( text[pos] == '+' || text[pos] == '-' ) ){
      int oh = 0, om = 0;
      if( std::sscanf( text.c_str( ) + pos + 1, "%d:%d", &oh, &om ) < 1 ) return false;
      offset = ( text[pos] == '-' ? -1 : 1 ) * ( oh * 3600L + om * 60L );
    }
    else if( pos >= text.size( ) || text[pos] != 'Z' ){
      return false;                                         // local time: unknown zone
    }

    std::tm t{};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d;
    t.tm_hour = h; t.tm_min = mi; t.tm_sec = s;
    epoch = static_cast<long long>( timegm( &t ) ) - offset;
    return true;
  }

}

// ---------------------------------------------------------------------------
// Headers
// ---------------------------------------------------------------------------

bool RUReader::IsCoincidenceFile( const std::string& path )
{
  std::ifstream input( path.c_str( ), std::ios::binary );
  if( !input.is_open( ) ) return false;
  char start[7] = { 0 };
  input.read( start, 6 );
  if( input.gcount( ) < 6 ) return false;
  return std::memcmp( start, kMagic, 5 ) == 0 && ( start[5] == '\n' || start[5] == '\r' );
}

bool RUReader::LoadCoincidencePart( const std::string& path, CoincPart& part )
{
  part = CoincPart( );
  part.path = path;

  struct stat info;
  if( stat( path.c_str( ), &info ) != 0 ){
    std::cerr << "ERROR: Input file '" << path << "' does not exist!" << std::endl;
    return false;
  }
  part.size = static_cast<uint64_t>( info.st_size );

  std::ifstream input( path.c_str( ), std::ios::binary );
  std::string magic;
  if( !input.is_open( ) || !std::getline( input, magic ) || StripSpace( magic ) != kMagic ){
    std::cerr << "ERROR: '" << path << "' is not a WebDAQ coincidence file "
              << "(it does not start with " << kMagic << ")." << std::endl;
    return false;
  }

  if( !std::getline( input, part.header ) ){
    std::cerr << "ERROR: '" << path << "' has no header line." << std::endl;
    return false;
  }
  // A header line without its newline is a file cut inside the header.
  part.dataOffset = input.eof( ) ? part.size : static_cast<uint64_t>( input.tellg( ) );
  if( !part.header.empty( ) && part.header.back( ) == '\r' ) part.header.pop_back( );

  JsonValue header;
  std::string error;
  if( !ParseJson( part.header, header, error ) || !header.IsObject( ) ){
    std::cerr << "ERROR: the header line of '" << path << "' is not a JSON object ("
              << ( error.empty( ) ? "not an object" : error ) << ")." << std::endl;
    return false;
  }

  if( const JsonValue* v = header.Get( "part" ) ) if( v->IsNumber( ) ) part.part = static_cast<long long>( v->number );
  if( const JsonValue* v = header.Get( "run" ) )  if( v->IsNumber( ) ) part.run  = static_cast<long long>( v->number );
  if( const JsonValue* v = header.Get( "created" ) ) part.created = v->AsText( );
  if( const JsonValue* v = header.Get( "offsets_ns" ) )
    part.offsets = part.header.substr( v->begin, v->end - v->begin );

  const JsonValue* boards = header.Get( "boards" );
  if( !boards || !boards->IsArray( ) || boards->items.empty( ) ){
    std::cerr << "ERROR: the header of '" << path << "' describes no board." << std::endl;
    return false;
  }

  for( size_t k = 0; k < boards->items.size( ); ++k ){
    const JsonValue& b = boards->items[k];
    const JsonValue* index = b.Get( "index" );
    const long long idx = ( index && index->IsNumber( ) ) ? static_cast<long long>( index->number )
                                                         : static_cast<long long>( k );
    if( idx < 0 || idx > 255 ){
      std::cerr << "ERROR: '" << path << "': board index " << idx
                << " does not fit the one byte of a record." << std::endl;
      return false;
    }

    // The Board branch holds the board's WebDAQ id, as for a .caendat (the
    // Analysis page finds the calibration of a board by it); an id that is not
    // a number falls back to the index, as WebDAQ's own converter does.
    const JsonValue* idValue = b.Get( "id" );
    const std::string idText = idValue ? StripSpace( idValue->AsText( ) ) : "";
    long long id = idx;
    char* end = nullptr;
    const long long parsed = idText.empty( ) ? 0 : std::strtoll( idText.c_str( ), &end, 10 );
    if( !idText.empty( ) && end && *end == '\0' ) id = parsed;
    else std::cerr << "WARNING: '" << path << "': board id '" << idText
                   << "' is not a number, writing its index " << idx << " instead." << std::endl;
    if( id < 0 || id > 65535 ){
      std::cerr << "ERROR: '" << path << "': board id " << id
                << " does not fit the Board branch (0-65535)." << std::endl;
      return false;
    }

    if( part.boardIds.size( ) <= static_cast<size_t>( idx ) ) part.boardIds.resize( idx + 1, -1 );
    part.boardIds[idx] = static_cast<int>( id );

    CoincBoard board;
    if( const JsonValue* v = b.Get( "name" ) ) board.name = v->AsText( );
    if( const JsonValue* v = b.Get( "dpp" ) )  board.dpp  = v->AsText( );
    // The same rule as WebDAQ: a firmware whose name ends with PSD has a short
    // and a long charge; anything else one energy.
    std::string upper = board.dpp;
    std::transform( upper.begin( ), upper.end( ), upper.begin( ), ::toupper );
    board.psd = upper.size( ) >= 3 && upper.compare( upper.size( ) - 3, 3, "PSD" ) == 0;

    auto known = fCoincBoards.find( static_cast<int>( id ) );
    if( known == fCoincBoards.end( ) ) fCoincBoards[static_cast<int>( id )] = board;
    else if( known->second.psd != board.psd )
      std::cerr << "WARNING: '" << path << "' describes board " << id << " as " << board.dpp
                << ", an earlier part as " << known->second.dpp << ". Keeping "
                << known->second.dpp << "." << std::endl;
  }

  return true;
}

void RUReader::WriteCoincidenceHeaders( TDirectory* where ) const
{
  for( const CoincPart& p : fCoincParts ){
    std::string suffix;
    if( p.part > 0 ){
      std::ostringstream s;
      s << "_" << std::setw( 4 ) << std::setfill( '0' ) << p.part;
      suffix = s.str( );
    }
    TNamed header( ( "CoincidenceHeader" + suffix ).c_str( ), p.header.c_str( ) );
    where->WriteTObject( &header, nullptr, "Overwrite" );
    TNamed offsets( ( "CoincidenceOffsets" + suffix ).c_str( ),
                    p.offsets.empty( ) ? "{}" : p.offsets.c_str( ) );
    where->WriteTObject( &offsets, nullptr, "Overwrite" );
  }
}

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

bool RUReader::ReadCoincidencePart( const CoincPart& part )
{
  std::ifstream input( part.path.c_str( ), std::ios::binary );
  if( !input.is_open( ) ){
    std::cerr << "ERROR: Could not open input file '" << part.path << "' for reading!" << std::endl;
    return false;
  }

  const uint64_t dataBytes = part.size - part.dataOffset;
  const uint64_t records   = dataBytes / kRecordBytes;
  const uint64_t partial   = dataBytes % kRecordBytes;

  // A file cut inside a record (a run that was killed): the record being
  // written belonged to the last event or started the next one, so the last
  // event may miss hits and is dropped whole, as read_coincidence_file does.
  bool     dropLast  = false;
  uint64_t lastEvent = 0;
  if( partial && records ){
    unsigned char rec[kRecordBytes];
    input.seekg( static_cast<std::streamoff>( part.dataOffset + ( records - 1 ) * kRecordBytes ) );
    input.read( reinterpret_cast<char*>( rec ), kRecordBytes );
    if( input.gcount( ) != static_cast<std::streamsize>( kRecordBytes ) ){
      std::cerr << "ERROR: cannot read '" << part.path << "'." << std::endl;
      return false;
    }
    dropLast  = true;
    lastEvent = Le64( rec );
  }
  if( partial ){
    fCoincStats.partialBytes += partial;
    std::ostringstream msg;
    msg << "NOTE: '" << part.path << "' ends inside a record (" << partial
        << " byte(s)); its last event is left out.";
    ReportLine( msg.str( ) );
  }

  input.clear( );
  input.seekg( static_cast<std::streamoff>( part.dataOffset ) );
  fBytesDone += part.dataOffset;

  const uint64_t unitPs  = TimeUnitPicoseconds( fTimeUnit );
  const uint64_t perRead = std::max<uint64_t>( 1, ( fBufferWords * sizeof(uint32_t) ) / kRecordBytes );
  std::vector<unsigned char> buffer( std::min( perRead, std::max<uint64_t>( records, 1 ) ) * kRecordBytes );

  bool     havePrevious  = false;
  uint64_t previousEvent = 0;
  uint64_t done          = 0;

  while( done < records ){
    const uint64_t n = std::min<uint64_t>( records - done, buffer.size( ) / kRecordBytes );
    input.read( reinterpret_cast<char*>( buffer.data( ) ), static_cast<std::streamsize>( n * kRecordBytes ) );
    if( static_cast<uint64_t>( input.gcount( ) ) != n * kRecordBytes ){
      std::cerr << "ERROR: '" << part.path << "' became shorter while it was read." << std::endl;
      return false;
    }

    for( uint64_t k = 0; k < n; ++k ){
      const unsigned char* r = buffer.data( ) + k * kRecordBytes;

      const uint64_t event = Le64( r );
      if( dropLast && event == lastEvent ){ ++fCoincStats.truncatedHits; continue; }

      const int64_t  timePs  = static_cast<int64_t>( Le64( r + 8 ) );
      const uint32_t kevBits = Le32( r + 16 );
      float kev;
      std::memcpy( &kev, &kevBits, sizeof kev );
      const uint16_t energy  = Le16( r + 20 );
      const uint16_t eshort  = Le16( r + 22 );
      const uint16_t gates   = Le16( r + 24 );
      const uint8_t  index   = r[26];
      const uint8_t  channel = r[27];
      const uint8_t  flags   = r[28];

      if( index >= part.boardIds.size( ) || part.boardIds[index] < 0 ){
        if( ++fCoincStats.unknownBoards <= 5 ){
          std::ostringstream msg;
          msg << "WARNING: '" << part.path << "': a hit of board index " << int( index )
              << ", which the header does not list. Skipping it.";
          ReportLine( msg.str( ) );
        }
        continue;
      }
      const int  id  = part.boardIds[index];
      const bool psd = fCoincBoards[id].psd;
      if( psd && fIgnorePsdBoards ){ ++fCoincStats.psdSkipped; continue; }

      if( !havePrevious || event != previousEvent ) ++fCoincStats.events;
      havePrevious  = true;
      previousEvent = event;

      if( timePs < 0 ) ++fCoincStats.negativeTimes;

      fEvent     = event;
      fEnergyKeV = kev;
      fGates     = gates;
      fBoard     = static_cast<uint16_t>( id );
      fChannel   = channel;
      fTimeStamp = timePs < 0 ? 0 : static_cast<uint64_t>( timePs ) / unitPs;
      fPu        = ( flags & kFlagPileUp ) != 0;
      fSatu      = ( flags & kFlagSatu ) != 0;
      fLost      = ( flags & kFlagLost ) != 0;
      fTrigLost  = false;
      fExtras    = flags;
      fExtras2   = 0;
      // As for a .caendat: PHA boards fill Energy, PSD boards the two charges.
      fEnergies  = psd ? 0 : energy;
      fQLong     = psd ? energy : 0;
      fQShort    = psd ? eshort : 0;

      if( fVerbose > 1 ){
        std::ostringstream msg;
        msg << "event " << event << " board " << id << " ch " << int( channel ) << " t " << timePs
            << " ps energy " << energy << " short " << eshort << " keV " << kev
            << " gates 0x" << std::hex << gates << " flags 0x" << int( flags ) << std::dec;
        ReportLine( msg.str( ) );
      }

      FillTree( );

      ++fCoincStats.hits;
      ++fStats.totalEvents;
      ++fCoincHits[std::make_pair( id, int( channel ) )];
    }

    done       += n;
    fBytesDone += n * kRecordBytes;
    UpdateProgress( );
  }

  fBytesDone += partial;
  return true;
}

// ---------------------------------------------------------------------------
// Driving
// ---------------------------------------------------------------------------

bool RUReader::ReadCoincidence( const std::vector<std::string>& inputFiles, const std::string& out )
{
  const size_t lastSlash = out.find_last_of( "/\\" );
  if( lastSlash != std::string::npos ){
    const std::string outDir = out.substr( 0, lastSlash );
    struct stat info;
    if( stat( outDir.c_str( ), &info ) != 0 ){
      std::cerr << "ERROR: Output directory '" << outDir << "' does not exist!" << std::endl;
      return false;
    }
  }

  fFileOutName = out;
  fCoincidence = true;

  if( fTimeUnit == TimeUnit::Raw ){
    std::cout << "NOTE: a coincidence file holds times in ps, not board counters: "
              << "--ts-unit raw writes ps." << std::endl;
    fTimeUnit = TimeUnit::Picosecond;
  }
  if( !fUserNames.empty( ) || !fWaveSelect.empty( ) )
    std::cout << "NOTE: -d and -w do not apply to coincidence files, ignoring them." << std::endl;

  if( fUseRunContext ) fRunContext.Load( fRunContextDir );

  // Every header first: together they say which boards, hence which
  // branches, the tree has, and they go into the file before any data.
  for( const std::string& path : inputFiles ){
    CoincPart part;
    if( !LoadCoincidencePart( path, part ) ) return false;
    fCoincParts.push_back( part );
  }
  std::stable_sort( fCoincParts.begin( ), fCoincParts.end( ),
                    []( const CoincPart& a, const CoincPart& b ){ return a.part < b.part; } );

  for( size_t k = 1; k < fCoincParts.size( ); ++k ){
    if( fCoincParts[k].run != fCoincParts[0].run )
      std::cerr << "WARNING: '" << fCoincParts[k].path << "' is from run " << fCoincParts[k].run
                << ", '" << fCoincParts[0].path << "' from run " << fCoincParts[0].run << "." << std::endl;
    if( fCoincParts[k].part == fCoincParts[k-1].part )
      std::cerr << "WARNING: '" << fCoincParts[k-1].path << "' and '" << fCoincParts[k].path
                << "' are both part " << fCoincParts[k].part << "." << std::endl;
  }

  long long epoch = 0;
  if( IsoToEpoch( fCoincParts[0].created, epoch ) && epoch > 0 )
    fStartTime = static_cast<uint32_t>( epoch );

  std::cout << std::endl << "--------------- WebDAQ coincidence file ---------------" << std::endl;
  for( const CoincPart& p : fCoincParts ){
    std::cout << "Part " << p.part << ": " << p.path << " ("
              << ( p.size - p.dataOffset ) / kRecordBytes << " records)" << std::endl;
    fBytesTotal += p.size;
  }
  for( const auto& b : fCoincBoards )
    std::cout << "Board " << b.first << ": " << b.second.name << ", " << b.second.dpp
              << ( b.second.psd ? " (EnergyShort, EnergyLong)" : " (Energy)" ) << std::endl;
  std::cout << "Times as recorded (offsets_ns not applied), written as: "
            << TimeUnitName( fTimeUnit ) << std::endl;
  std::cout << "-------------------------------------------------------" << std::endl << std::endl;

  if( !InitializeROOT( ) ) return false;

  fStats.startTime = std::chrono::steady_clock::now( );
  fProgressStart   = fStats.startTime;
  fProgressLast    = fStats.startTime;

  bool ok = true;
  for( size_t k = 0; k < fCoincParts.size( ) && ok; ++k )
    ok = ReadCoincidencePart( fCoincParts[k] );

  FinishProgress( );
  fStats.endTime = std::chrono::steady_clock::now( );
  return ok;
}

void RUReader::PrintCoincidenceStatistics( ) const
{
  std::cout << "\n" << std::string( 60, '=' ) << std::endl;
  std::cout << "                   CONVERSION STATISTICS" << std::endl;
  std::cout << std::string( 60, '=' ) << std::endl;

  const double seconds =
    std::chrono::duration_cast<std::chrono::duration<double>>( fStats.endTime - fStats.startTime ).count( );

  std::ostringstream out;
  out << std::fixed << std::setprecision( 2 );
  out << "Processing time:      " << seconds << " seconds\n";
  out << "Time stamp unit:      " << TimeUnitName( fTimeUnit ) << "\n";
  out << "Coincidence parts:    " << fCoincParts.size( ) << "\n";
  out << "Hits written:         " << fCoincStats.hits << "\n";
  out << "Events:               " << fCoincStats.events << "\n";
  if( fCoincStats.partialBytes )
    out << "Cut short:            " << fCoincStats.partialBytes << " byte(s) of a partial record, "
        << fCoincStats.truncatedHits << " hit(s) of the incomplete last event left out\n";
  if( fCoincStats.unknownBoards )
    out << "WARNING: " << fCoincStats.unknownBoards << " hit(s) of a board the header does not list, left out\n";
  if( fCoincStats.psdSkipped )
    out << "PSD hits left out:    " << fCoincStats.psdSkipped << " (--ignore-psd-boards)\n";
  if( fCoincStats.negativeTimes )
    out << "WARNING: " << fCoincStats.negativeTimes << " hit(s) with a negative time, written as 0\n";

  out << "\nHits per Channel:\n";
  int board = -1;
  for( const auto& h : fCoincHits ){
    if( h.first.first != board ){
      board = h.first.first;
      auto b = fCoincBoards.find( board );
      out << "  Board " << board << " (" << ( b != fCoincBoards.end( ) ? b->second.name : "" ) << "):\n";
    }
    out << "    Ch " << std::setw( 2 ) << h.first.second << ": " << std::setw( 10 ) << h.second << " hits\n";
  }

  std::cout << out.str( );
  std::cout << std::string( 60, '=' ) << std::endl;
}
