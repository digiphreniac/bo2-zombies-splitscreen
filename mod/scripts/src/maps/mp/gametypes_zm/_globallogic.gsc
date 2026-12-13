// t6mod: maps/mp/gametypes_zm/_globallogic.gsc, written for this mod.
//
// The game's own copy of this script ships only in the online "fastfile of the day", so without it no zombies
// match starts offline. This file is not that script: it is a small, zombies-only stand-in that gives the
// shipped scripts the functions they import from this name (tools/gsc_imports.py) and the level / game state
// they read. Everything zombies does itself (rounds, scoring, game over) stays in maps/mp/zombies/_zm.gsc and
// maps/mp/gametypes_zm/_zm_gametype.gsc. The only split-screen parts are t6mod_hotjoin() and t6mod_endview().
#include maps\mp\_utility;
#include common_scripts\utility;
#include maps\mp\gametypes_zm\_globallogic_utils;

// --- called by _zm_gametype::main() before the gametype sets its own limits and callbacks -------------------
init()
{
    setdvar( "t6mod_endgame", 0 );

    level.script = tolower( getdvar( "mapname" ) );
    level.gametype = tolower( getdvar( "g_gametype" ) );
    level.splitscreen = issplitscreen();
    level.splitscreen_playercount = t6mod_dvarint( "splitscreen_playerCount", 1 );
    level.onlinegame = sessionmodeisonlinegame();
    level.systemlink = sessionmodeissystemlink();
    platform = [];
    foreach ( name in array( "xenon", "ps3", "wiiu" ) )
        platform[name] = getdvar( name + "Game" ) == "true";
    level.xenon = platform["xenon"];
    level.ps3 = platform["ps3"];
    level.wiiu = platform["wiiu"];
    level.console = level.xenon || level.ps3 || level.wiiu;

    t6mod_teams();
    t6mod_rules();
    t6mod_matchstate();

    // match type ids other scripts compare against
    level.gamemode_public_match = 0;
    level.gamemode_private_match = 1;
    level.gamemode_local_splitscreen = 2;
    level.gamemode_wager_match = 3;
    level.gamemode_theater = 5;
    level.gamemode_league_match = 6;

    if ( !isdefined( game["tiebreaker"] ) )
        game["tiebreaker"] = 0;

    foreach ( name in array( "scr_oldschool", "ui_guncycle", "ui_weapon_tiers" ) )
    {
        if ( getdvar( name ) == "" )
            setdvar( name, "0" );
        makedvarserverinfo( name );
    }
    setdvar( "ui_text_endreason", "" );
    makedvarserverinfo( "ui_text_endreason", "" );
    setmatchflag( "bomb_timer", 0 );

    maps\mp\gametypes_zm\_globallogic_ui::init();
    level thread t6mod_teamstatusloop();
}

// two teams: the players ("allies") and the zombies ("axis"), with the per-team lists other scripts index
t6mod_teams()
{
    level.teambased = 1;
    level.multiteam = 0;
    level.zombie_team = "axis";
    level.teams = [];
    level.teamindex = [];
    level.otherteam = [];
    level.teampostfix = [];
    level.teamindex["neutral"] = 0;
    sides = array( "allies", "axis" );
    postfix = array( "us", "ru" );
    for ( i = 0; i < sides.size; i++ )
    {
        level.teams[sides[i]] = sides[i];
        level.teamindex[sides[i]] = i + 1;
        level.otherteam[sides[i]] = sides[1 - i];
        level.teampostfix[sides[i]] = postfix[i];
    }
    level.teamcount = sides.size;

    level.players = [];
    level.activeplayers = [];
    level.placement = [];
    level.placement["all"] = [];
    level.deadplayers = [];
    level.aliveplayers = [];
    level.alivecount = [];
    level.playercount = [];
    level.lastalivecount = [];
    level.everexisted = [];
    level.wavedelay = [];
    level.lastwave = [];
    level.waveplayerspawnindex = [];
    foreach ( team in level.teams )
    {
        level.deadplayers[team] = [];
        level.aliveplayers[team] = [];
        level.placement[team] = [];
        level.alivecount[team] = 0;
        level.playercount[team] = 0;
        level.lastalivecount[team] = 0;
        level.everexisted[team] = 0;
        level.wavedelay[team] = 0;
        level.lastwave[team] = 0;
        level.waveplayerspawnindex[team] = 0;
    }
}

// the multiplayer rule switches the shared gametype scripts read; zombies uses none of these features
t6mod_rules()
{
    level.rankedmatch = 0;
    level.wagermatch = 0;
    level.leaguematch = 0;
    level.custommatch = 0;
    level.pregame = 0;
    level.oldschool = 0;
    level.hardcoremode = 0;
    level.friendlyfire = 0;
    level.forceradar = 0;
    level.killcam = 0;
    level.perksenabled = 0;
    level.allowhitmarkers = 0;
    level.onlyheadshots = 0;
    level.disableweapondrop = 1;
    level.disablecac = 1;
    level.defaultclass = "CLASS_CUSTOM1";
    level.maxspecialties = 0;
    level.minimumallowedteamkills = -1;
    level.teamkillpointloss = 0;
    level.teamkillspawndelay = 0;
    level.deathpointloss = 0;
    level.playersprinttime = 4;
    level.bulletdamagescalar = 1;
    level.playermaxhealth = 100;
    level.playerrespawndelay = 0;
    level.waverespawndelay = 0;
    level.playerforcerespawn = 1;
    level.playerqueuedrespawn = 0;
    level.useintermissionpointsonwavespawn = 0;
    level.usingrampage = 0;
    level.usingscorestreaks = 0;
    level.rampagebonusscale = 0;
    level.roundscorecarry = 0;
    level.livesdonotreset = 0;
    level.maxplayercount = 0;
    level.postroundtime = 5;
    level.timercountdown = 0;
    level.skipvote = 1;

    // voice chat: everyone hears everyone (all on one machine anyway)
    level.voip = spawnstruct();
    level.voip.deadchatwithdead = 1;
    level.voip.deadchatwithteam = 1;
    level.voip.deadhearteamliving = 1;
    level.voip.deadhearallliving = 1;
    level.voip.everyonehearseveryone = 1;
    level.voip.deadhearkiller = 1;
    level.voip.killershearvictim = 1;
}

t6mod_matchstate()
{
    level.gameended = 0;
    level.forcedend = 0;
    level.hostforcedend = 0;
    level.ingraceperiod = 0;
    level.inprematchperiod = 0;
    level.inovertime = 0;
    level.infinalfight = 0;
    level.intermission = 0;
    level.prematchperiod = 0;
    level.graceperiod = 0;
    level.gameforfeited = 0;

    // counters the shipped scripts only add to (_zm_weapons counts every shot fired)
    level.globalshotsfired = 0;
    level.globalcrossbowfired = 0;
    level.globalkillstreaksdestroyed = 0;
    level.globallarryskilled = 0;
}

t6mod_dvarint( name, def )
{
    if ( getdvar( name ) == "" )
        return def;
    return getdvarint( name );
}

// --- CodeCallback_StartGameType (level.callbackstartgametype, set by _callbacksetup) ----------------------
callback_startgametype()
{
    level.prematchperiod = 0;
    level.intermission = 0;
    foreach ( shader in array( "white", "black" ) )
        precacheshader( shader );
    foreach ( icon in array( "hud_status_dead", "hud_status_connecting" ) )
        precachestatusicon( icon );

    level.spectatetype = getgametypesetting( "spectateType" );
    if ( !isdefined( level.spectatetype ) )
        level.spectatetype = 1;

    level.allow_teamchange = "0";   // _zm_gametype stores an int; _globallogic_ui compares it with strings
    setmatchflag( "cg_drawSpectatorMessages", 1 );
    setmatchflag( "game_ended", 0 );

    if ( !isdefined( game["gamestarted"] ) )
    {
        t6mod_firstround();
        [[ level.onprecachegametype ]]();
        game["gamestarted"] = 1;
    }

    foreach ( key in array( "timepassed", "roundsplayed" ) )
    {
        if ( !isdefined( game[key] ) )
            game[key] = 0;
    }
    setroundsplayed( game["roundsplayed"] );
    foreach ( key in array( "roundwinner", "roundswon" ) )
    {
        if ( !isdefined( game[key] ) )
            game[key] = [];
    }
    if ( !isdefined( game["roundswon"]["tie"] ) )
        game["roundswon"]["tie"] = 0;
    if ( !isdefined( game["switchedsides"] ) )
        game["switchedsides"] = 0;

    level.teamspawnpoints = [];
    level.spawn_point_team_class_names = [];
    foreach ( team in level.teams )
    {
        if ( !isdefined( game["roundswon"][team] ) )
            game["roundswon"][team] = 0;
        level.teamspawnpoints[team] = [];
        level.spawn_point_team_class_names[team] = [];
    }

    t6mod_matchstate();
    setdvar( "g_gameEnded", 0 );
    level.starttime = gettime();
    level.discardtime = 0;
    level.objidstart = 0;
    level.timelimitoverride = 0;
    level.lastslowprocessframe = 0;
    level.lastsurvivorcheck = 0;
    level.matchbonus = 0;
    level.lastbonusoldscore = 0;
    level.killstreaksenabled = 0;
    level.rankenabled = 0;
    level.allowannouncer = 0;
    level.allowbattlechatter = 0;
    level.usestartspawns = 1;
    level.spawnsystem_init_done = 0;

    // limits the gametype did not set: none (zombies ends the game itself)
    if ( !isdefined( level.timelimit ) ) level.timelimit = 0;
    if ( !isdefined( level.scorelimit ) ) level.scorelimit = 0;
    if ( !isdefined( level.roundlimit ) ) level.roundlimit = 1;
    if ( !isdefined( level.roundwinlimit ) ) level.roundwinlimit = 0;
    if ( !isdefined( level.numlives ) ) level.numlives = 0;

    level thread maps\mp\gametypes_zm\_hud::init();
    level thread maps\mp\gametypes_zm\_hud_message::init();
    level thread maps\mp\gametypes_zm\_damagefeedback::init();
    level thread maps\mp\gametypes_zm\_spectating::init();
    level thread maps\mp\gametypes_zm\_gameobjects::init();
    level thread maps\mp\gametypes_zm\_spawnlogic::init();
    level thread maps\mp\gametypes_zm\_globallogic_audio::init();
    // registers the "grenade_rumble" rumble that TranZit's client script plays (an unregistered rumble is a
    // fatal error for controller players)
    maps\mp\gametypes_zm\_shellshock::init();
    level thread t6mod_weaponobjects();

    [[ level.onstartgametype ]]();

    level thread t6mod_startmatch();
}

// game[] defaults for a new match: team names, the strings and menus the shared scripts look up
t6mod_firstround()
{
    defaults = [];
    defaults["allies"] = "seals";
    defaults["axis"] = "pmc";
    defaults["attackers"] = "axis";
    defaults["defenders"] = "allies";
    foreach ( key, value in defaults )
    {
        if ( !isdefined( game[key] ) )
            game[key] = value;
    }
    game["state"] = "playing";
    game["totalKills"] = 0;
    game["side_bets"] = 0;

    game["strings"]["press_to_spawn"] = &"PLATFORM_PRESS_TO_SPAWN";
    game["strings"]["spawn_next_round"] = &"MP_SPAWN_NEXT_ROUND";
    game["strings"]["waiting_to_spawn"] = &"MP_WAITING_TO_SPAWN";
    game["strings"]["you_will_spawn"] = &"MP_YOU_WILL_RESPAWN";
    game["strings"]["match_starting_in"] = &"MP_MATCH_STARTING_IN";
    game["strings"]["tie"] = &"MP_MATCH_TIE";
    game["strings"]["round_draw"] = &"MP_ROUND_DRAW";
    game["strings"]["enemies_eliminated"] = &"MP_ENEMIES_ELIMINATED";
    game["strings"]["score_limit_reached"] = &"MP_SCORE_LIMIT_REACHED";
    game["strings"]["round_limit_reached"] = &"MP_ROUND_LIMIT_REACHED";
    game["strings"]["time_limit_reached"] = &"MP_TIME_LIMIT_REACHED";
    game["strings"]["players_forfeited"] = &"MP_PLAYERS_FORFEITED";
    game["strings"]["other_teams_forfeited"] = &"MP_OTHER_TEAMS_FORFEITED";
    foreach ( team in level.teams )
    {
        foreach ( suffix in array( "_win", "_win_round", "_mission_accomplished" ) )
            game["strings"][team + suffix] = &"MP_MATCH_TIE";
        game["strings"][team + "_eliminated"] = &"MP_ENEMIES_ELIMINATED";
        game["strings"][team + "_forfeited"] = &"MP_PLAYERS_FORFEITED";
        game["strings"][team + "_name"] = team;
        game["icons"][team] = "";
        game["teamScores"][team] = 0;
        game["totalKillsTeam"][team] = 0;
    }

    // menu names: key, menu
    menus = array( "team", "team_marinesopfor", "initteam_allies", "initteam_marines", "initteam_axis", "initteam_opfor",
        "class", "class", "controls", "ingame_controls", "options", "ingame_options", "leavegame", "popup_leavegame",
        "wager_side_bet", "sidebet", "wager_side_bet_player", "sidebet_player" );
    for ( i = 0; i < menus.size; i += 2 )
        game["menu_" + menus[i]] = menus[i + 1];
    foreach ( variant in array( "", "_allies", "_axis", "_offline", "_wager", "_custom", "_barebones" ) )
    {
        menu = "changeclass";
        if ( variant == "_wager" || variant == "_custom" || variant == "_barebones" )
            menu = menu + variant;
        game["menu_changeclass" + variant] = menu;
    }
}

// Weapon objects (grenade, claymore and knife watchers, player.lastfiretime): gametypes_zm\_weapons::init()
// would start them, but it precaches multiplayer-only items. Start just _weaponobjects, once _zm_weapons has
// installed its on-connect override. Without player.lastfiretime, TranZit's sleeping depot zombies all wake
// the moment a player spawns.
t6mod_weaponobjects()
{
    while ( !isdefined( level._weaponobjects_on_player_connect_override ) )
        wait 0.05;

    level.hackertooltargets = [];
    if ( !isdefined( level.grenadelauncherdudtime ) )
        level.grenadelauncherdudtime = 0;
    if ( !isdefined( level.throwngrenadedudtime ) )
        level.throwngrenadedudtime = 0;
    maps\mp\gametypes_zm\_weaponobjects::init();
}

t6mod_startmatch()
{
    thread maps\mp\gametypes_zm\_globallogic_utils::gametimer();
    level.timerstopped = 0;

    flags = [];
    flags["DeadChatWithDead"] = level.voip.deadchatwithdead;
    flags["DeadChatWithTeam"] = level.voip.deadchatwithteam;
    flags["DeadHearTeamLiving"] = level.voip.deadhearteamliving;
    flags["DeadHearAllLiving"] = level.voip.deadhearallliving;
    flags["EveryoneHearsEveryone"] = level.voip.everyonehearseveryone;
    flags["DeadHearKiller"] = level.voip.deadhearkiller;
    flags["KillersHearVictim"] = level.voip.killershearvictim;
    foreach ( name, value in flags )
        setmatchtalkflag( name, value );

    level.ingraceperiod = 0;
    level.prematch_over = 1;
    level notify( "prematch_over" );
    updateteamstatus();
    level thread t6mod_hotjoin();
    level thread t6mod_endview();
}

// --- split screen -------------------------------------------------------------------------------------------

// A local player who presses start after round 1 began joins as a spectator until the round ends (zombies'
// hot join). On one machine they should play at once: spawn them the way the round-end respawn does.
// Also keeps level.splitscreen current (true with 2+ local players: the console's split-screen paths, such as
// the larger game over text).
t6mod_hotjoin()
{
    level endon( "game_ended" );

    for (;;)
    {
        wait 1;
        level.splitscreen = issplitscreen();

        if ( !isdefined( level.spawnplayer ) || is_true( level.intermission ) )
            continue;

        foreach ( player in level.players )
        {
            if ( !isdefined( player ) || isdefined( player.t6mod_joined ) || !is_true( player.is_hotjoin ) )
                continue;
            if ( player.sessionstate != "spectator" )
                continue;

            player.t6mod_joined = 1;
            player [[ level.spawnplayer ]]();
        }
    }
}

// At game over every view shows the game over text; once the intermission camera starts (zombies notifies
// "intermission") the mod's DLL shows one full-screen view, since every player gets the same camera.
t6mod_endview()
{
    level waittill( "intermission" );
    setdvar( "t6mod_endgame", 1 );
}

// --- functions the shipped scripts import from _globallogic ---------------------------------------------------

blank( arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8, arg9, arg10 )
{
}

t6mod_teamstatusloop()
{
    level endon( "game_ended" );

    for (;;)
    {
        wait 0.5;
        updateteamstatus();
    }
}

// per-team counts and lists of playing players
updateteamstatus()
{
    level notify( "updating_team_status" );
    level endon( "updating_team_status" );
    level endon( "game_ended" );
    waittillframeend;

    active = [];
    foreach ( team in level.teams )
    {
        level.lastalivecount[team] = level.alivecount[team];
        alive = [];
        total = 0;
        foreach ( player in level.players )
        {
            if ( !isdefined( player ) || !isdefined( player.team ) || player.team != team )
                continue;
            total++;
            if ( player.sessionstate == "playing" )
            {
                alive[alive.size] = player;
                active[active.size] = player;
            }
        }
        level.playercount[team] = total;
        level.alivecount[team] = alive.size;
        level.aliveplayers[team] = alive;
        if ( alive.size > 0 )
            level.everexisted[team] = 1;
    }
    level.activeplayers = active;
}

// wave respawns: notify each team whose wave delay has passed (zombies sets no delay)
wavespawntimer()
{
    level endon( "game_ended" );

    while ( game["state"] == "playing" )
    {
        now = gettime();
        foreach ( team in level.teams )
        {
            if ( level.wavedelay[team] <= 0 || now - level.lastwave[team] <= level.wavedelay[team] * 1000 )
                continue;
            level.lastwave[team] = now;
            level.waveplayerspawnindex[team] = 0;
            level notify( "wave_respawn_" + team );
        }
        wait 0.05;
    }
}

listenforgameend()
{
    self waittill( "host_sends_endgame" );
    level.hostforcedend = 1;
    level notify( "end_game" );
}

// the host quits: end the game once
forceend()
{
    if ( !level.hostforcedend && !level.forcedend )
    {
        level.forcedend = 1;
        level.hostforcedend = 1;
        level notify( "end_game" );
    }
}

killserverpc()
{
    forceend();
}

endgame( winner, endreasontext )
{
    if ( level.gameended || game["state"] == "postgame" )
        return;

    level.gameended = 1;
    level.gameendtime = gettime();
    game["state"] = "postgame";
    setdvar( "g_gameEnded", 1 );
    setmatchflag( "game_ended", 1 );
    level notify( "game_ended" );
    level notify( "end_game" );
}

// the team with the highest game[gamestat], or "tie"
determineteamwinnerbygamestat( gamestat )
{
    result = "tie";
    top = undefined;

    if ( !isdefined( game[gamestat] ) )
        return result;

    foreach ( team in level.teams )
    {
        if ( !isdefined( game[gamestat][team] ) )
            continue;
        v = game[gamestat][team];
        if ( isdefined( top ) && v == top )
            result = "tie";
        else if ( !isdefined( top ) || v > top )
        {
            top = v;
            result = team;
        }
    }
    return result;
}

checkscorelimit()
{
}

checkteamscorelimitsoon( team )
{
}

registerfriendlyfiredelay( dvarstring, defaultvalue, minvalue, maxvalue )
{
    level.friendlyfiredelay = 0;
    level.friendlyfiredelaytime = defaultvalue;
}

getcurrentgamemode()
{
    if ( level.onlinegame )
        return "publicmatch";
    return "localmatch";
}

incrementmatchcompletionstat( gamemode, playedorhosted, stat )
{
}

// seconds since the match started
getgamelength()
{
    if ( isdefined( level.starttime ) )
        return ( gettime() - level.starttime ) / 1000;
    return 0;
}

getkillstreaks( player )
{
    return [];
}

bbplayermatchend( gamelength, endreasonstring, gameover )
{
}

gamehistoryplayerquit()
{
}

// drop this (disconnected) player from every placement list
removedisconnectedplayerfromplacement()
{
    foreach ( key, list in level.placement )
    {
        kept = [];
        foreach ( p in list )
        {
            if ( isdefined( p ) && p != self )
                kept[kept.size] = p;
        }
        level.placement[key] = kept;
    }
}
