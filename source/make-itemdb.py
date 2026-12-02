#!/usr/bin/env python3
"""Builds the Wikidata side of the word lists, from extract-wikidata -i:

  make-itemdb.py wikidata-items.tsv OUTDIR

and writes into OUTDIR:

  lists/NAME.txt  entries of each category list (@film, @pokemon, ...), one
                  per line, for make-list; also lists/wikidata.txt, every
                  name (of 40 characters or less) of every item with
                  articles in --wikidata-sitelinks Wikipedias (@wikidata),
                  and lists/aka.txt, the names of things in categories
                  that their lists leave out (@aka: nicknames, birth names)
  itemdb.bin      the items in those categories with their facts and how
                  well known they are, for qualified lists such as
                  @actor:american:male and @film:top500 (find-expr reads it
                  from the list directory; see item-db.h)
  qualifiers.tsv  "qualifier<TAB>items" for suggestions while typing
  lookup.tsv      "normalized name<TAB>Qid<TAB>name<TAB>description<TAB>
                  categories", sorted, for the web page's "what is this"

Categories are the curated ones below plus every class with at least
--min-class items (counting items with articles in two Wikipedias), named by
their English label ("pokemonspecies" too, though @pokemon is curated). An
item is in a category if it's an instance of the class or of a subclass of
it (a few levels down), or for occupations if it has that occupation; a
few lists also go by position held (@pope), genre (@opera) or have the
kinds of their thing (@vegetable has carrot, a subclass of vegetable).

Qualifiers are words for facts: countries (by name or demonym: "american"
for citizenship, country or country of origin), genders, decades ("1990s"
for dates of publication or founding, "born1950s", "died1990s") and years,
and any item a fact points to by its name ("tomhanks" for films he's in,
"harrypotter" for its characters, "grass" for grass-type Pokemon).
"""

import argparse
import array
import collections
import gzip
import importlib.util
import math
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("fold", os.path.join(HERE, "gen-fold-table.py"))
fold_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fold_module)

_fold_cache = {}


def normalize(text):
    """Like NormalizeText in normalize.cpp (without the final space)."""
    out = []
    for ch in text:
        if ch.isascii():
            if ch.isalnum():
                out.append(ch.lower())
            elif ch != "'":
                out.append(" ")
            continue
        if ch not in _fold_cache:
            cp, mapped = ord(ch), None
            if any(lo <= cp <= hi for lo, hi in fold_module.RANGES):
                mapped = fold_module.fold(ch)
            _fold_cache[ch] = " " if mapped is None else mapped
        out.append(_fold_cache[ch])
    return " ".join("".join(out).split())


def squash(text):
    return normalize(text).replace(" ", "")


# Curated categories: list name -> classes (instance of, with subclasses).
CLASSES = {
    "person": ["Q5"], "character": ["Q95074"], "film": ["Q11424"],
    "tvseries": ["Q5398426"], "book": ["Q7725634", "Q571"], "album": ["Q482994"],
    # (Most songs, "Hey Jude" too, are "musical work/composition".)
    "song": ["Q7366", "Q134556", "Q105543609"], "ep": ["Q169930"], "band": ["Q215380"], "videogame": ["Q7889"],
    "boardgame": ["Q131436"], "painting": ["Q3305213"],
    "country": ["Q6256", "Q3624078", "Q3024240"], "city": ["Q515", "Q1549591"],
    "river": ["Q4022"], "mountain": ["Q8502"], "lake": ["Q23397"],
    "island": ["Q23442"], "element": ["Q11344"], "language": ["Q34770"],
    "company": ["Q4830453", "Q783794"], "brand": ["Q431289"],
    "sportsteam": ["Q12973014"], "deity": ["Q178885"], "food": ["Q2095", "Q746549"],
    "constellation": ["Q8928"],
    # More for puzzles
    "pokemon": ["Q3966183"], "dogbreed": ["Q39367"], "catbreed": ["Q43577"],
    "horsebreed": ["Q1160573"], "cocktail": ["Q134768"], "cheese": ["Q10943"],
    "dish": ["Q746549"], "beer": ["Q44"], "wine": ["Q282"],
    # (Most stage works are "dramatico-musical works" with a genre: see GENRES.)
    "musical": ["Q2743"], "opera": ["Q1344"], "ballet": ["Q58483088"],
    "play": ["Q25379"], "poem": ["Q5185279"], "novel": ["Q8261"],
    "comic": ["Q1004", "Q14406742"], "manga": ["Q8274"], "anime": ["Q63952888", "Q1107"],
    "podcast": ["Q24634210"], "website": ["Q35127"], "app": ["Q620615"],
    "programminglanguage": ["Q9143"], "font": ["Q17451"],
    "car": ["Q3231690"], "aircraft": ["Q15056993", "Q11436"], "ship": ["Q11446"],
    "rocket": ["Q41291"], "spacecraft": ["Q40218"], "train": ["Q870"],
    "planet": ["Q634"], "moon": ["Q2537"], "star": ["Q523"], "asteroid": ["Q3863"],
    "galaxy": ["Q318"], "mineral": ["Q7946"], "gemstone": ["Q83437"],
    "disease": ["Q12136"], "drug": ["Q12140"],
    "chemical": ["Q11173"], "aminoacid": ["Q8066"], "protein": ["Q8054"],
    "bone": ["Q265868"], "muscle": ["Q7365"], "organ": ["Q712378"],
    "sport": ["Q349"], "olympicsport": ["Q212434"], "game": ["Q11410"],
    "cardgame": ["Q142714"], "chessopening": ["Q103632"], "dance": ["Q11639"],
    "musicgenre": ["Q188451"], "filmgenre": ["Q201658"], "instrument": ["Q34379"],
    "currency": ["Q8142"], "religion": ["Q9174"], "mythcreature": ["Q2239243"],
    "greekdeity": ["Q22989102"], "fictionalplace": ["Q3895768"],
    "university": ["Q3918"], "school": ["Q3914"], "museum": ["Q33506"],
    "airport": ["Q1248784"], "stadium": ["Q483110"], "bridge": ["Q12280"],
    "castle": ["Q23413"], "church": ["Q16970"], "building": ["Q41176"],
    "skyscraper": ["Q11303"], "park": ["Q22698"], "nationalpark": ["Q46169"],
    "state": ["Q107390"], "usstate": ["Q35657"], "province": ["Q34876"],
    "capital": ["Q5119"], "county": ["Q28575"], "village": ["Q532"],
    "town": ["Q3957"], "desert": ["Q8514"], "volcano": ["Q8072"],
    "sea": ["Q165"], "ocean": ["Q9430"], "bay": ["Q39594"], "waterfall": ["Q34038"],
    "glacier": ["Q35666"], "cave": ["Q35509"], "forest": ["Q4421"],
    "hurricane": ["Q8092"], "earthquake": ["Q7944"], "war": ["Q198"],
    "battle": ["Q178561"], "treaty": ["Q131569"], "holiday": ["Q1445650"],
    "festival": ["Q132241"], "award": ["Q618779"], "tvchannel": ["Q2001305"],
    "radiostation": ["Q14350"], "newspaper": ["Q11032"], "magazine": ["Q41298"],
    "politicalparty": ["Q7278"], "sportsleague": ["Q623109"],
    "footballclub": ["Q476028"], "basketballteam": ["Q13393265"],
    "baseballteam": ["Q13027888"], "hockeyteam": ["Q4498974"],
    # (Famous horses are instances of "horse"; no item is a "racehorse".)
    # (Not "tree": its instances are single trees, "President" and such.)
    "racehorse": ["Q726"], "flower": ["Q506"],
    "fruit": ["Q3314483"], "vegetable": ["Q11004"], "spice": ["Q42527"],
    "herb": ["Q207123"], "drink": ["Q40050"], "liqueur": ["Q178780"],
    "pasta": ["Q178"], "bread": ["Q7802"], "dessert": ["Q182940"],
    "candy": ["Q185583"], "sauce": ["Q178359"], "soup": ["Q41415"],
    "fabric": ["Q1307432", "Q28823"], "color": ["Q1075"], "shape": ["Q207961"],
    "unit": ["Q47574"], "theorem": ["Q65943"], "constant": ["Q173227"],
    "symbol": ["Q80071"], "alphabet": ["Q9779"], "letter": ["Q9788"],
    "meme": ["Q2927074"], "toy": ["Q11422"],
    "doll": ["Q168658"], "weapon": ["Q728"], "firearm": ["Q12796"],
    "tank": ["Q12876"], "cryptocurrency": ["Q13479982"], "operatingsystem": ["Q9135"],
    "software": ["Q7397"], "computer": ["Q68"], "videogameconsole": ["Q8076"],
    "dynasty": ["Q164950"], "empire": ["Q48349"],
    "saint": ["Q43115"], "ancientcity": ["Q15661340"],
    "archaeologicalsite": ["Q839954"],
    "rollercoaster": ["Q204832"], "themepark": ["Q2416723"],
    "superhero": ["Q188784"], "tvcharacter": ["Q15773317"],
    "fictionalhuman": ["Q15632617"], "animatedcharacter": ["Q15711870"],
}
# Occupations (P106, with more specific occupations).
OCCUPATIONS = {
    "actor": ["Q33999"], "singer": ["Q177220"], "musician": ["Q639669"],
    "composer": ["Q36834"], "writer": ["Q36180"], "poet": ["Q49757"],
    "painter": ["Q1028181"], "politician": ["Q82955"], "scientist": ["Q901"],
    "athlete": ["Q2066131"], "footballer": ["Q937857"], "comedian": ["Q245068"],
    "director": ["Q2526255"], "rapper": ["Q2252262"], "guitarist": ["Q855091"],
    "drummer": ["Q386854"], "pianist": ["Q486748"], "dancer": ["Q5716684"],
    "model": ["Q4610556"], "chef": ["Q3499072"], "architect": ["Q42973"],
    "sculptor": ["Q1281618"], "photographer": ["Q33231"], "novelist": ["Q6625963"],
    "playwright": ["Q214917"], "journalist": ["Q1930187"], "philosopher": ["Q4964182"],
    "mathematician": ["Q170790"], "physicist": ["Q169470"], "chemist": ["Q593644"],
    "biologist": ["Q864503"], "astronomer": ["Q11063"], "astronaut": ["Q11631"],
    "inventor": ["Q205375"], "engineer": ["Q81096"], "economist": ["Q188094"],
    "historian": ["Q201788"], "lawyer": ["Q40348"], "judge": ["Q16533"],
    "physician": ["Q39631"], "nurse": ["Q186360"], "soldier": ["Q4991371"],
    "explorer": ["Q11900058"], "monarch": ["Q116"], "businessperson": ["Q43845"],
    "entrepreneur": ["Q131524"], "basketballplayer": ["Q3665646"],
    "baseballplayer": ["Q10871364"], "tennisplayer": ["Q10833314"],
    "golfer": ["Q11303721"], "boxer": ["Q11338576"], "wrestler": ["Q13474373"],
    "swimmer": ["Q10843402"], "cyclist": ["Q2309784"], "racingdriver": ["Q10841764"],
    "chessplayer": ["Q10873124"], "cricketer": ["Q12299841"],
    "icehockeyplayer": ["Q11774891"], "americanfootballplayer": ["Q19204627"],
    "youtuber": ["Q17125263"], "voiceactor": ["Q2405480"], "animator": ["Q266569"],
    "cartoonist": ["Q1114448"], "illustrator": ["Q644687"], "designer": ["Q5322166"],
    "fashiondesigner": ["Q3501317"], "magician": ["Q148401"], "spy": ["Q9352089"],
    "criminal": ["Q2159907"], "priest": ["Q42603"],
    "monk": ["Q733786"], "nun": ["Q191808"],
}
# People in a list by a position they held (P39, or a more specific one).
# (Other countries' leaders are qualifiers: @primeminister:canadian.)
POSITIONS = {
    "pope": ["Q19546"], "president": ["Q30461"], "primeminister": ["Q14212"],
    "uspresident": ["Q11696"], "usvicepresident": ["Q11699"],
    "ussenator": ["Q4416090"], "ussecretaryofstate": ["Q14213"],
    "ukprimeminister": ["Q14211"], "germanchancellor": ["Q4970706"],
    "unsecretarygeneral": ["Q81066"], "romanemperor": ["Q842606"],
    "pharaoh": ["Q37110"],
}
# Class lists that also take people (or characters) with an occupation.
EXTRA_OCCUPATIONS = {"superhero": ["Q188784"]}
# Stage works by genre (P136): La traviata is a "dramatico-musical work"
# whose genre is opera.
GENRES = {"opera": ["Q1344"], "musical": ["Q2743"], "ballet": ["Q41425"]}
STAGE_WORKS = ["Q58483083", "Q25379"]  # dramatico-musical work, play
# Lists whose things are mostly kinds (subclasses) rather than instances:
# Wikidata has carrot as a subclass of vegetable, the waltz as a subclass of
# ballroom dance and the femur as a subclass of long bone, so these lists
# have the classes under theirs too. (Not where those are mostly odd, as
# for bread, which has butter and hamburger, or organ, which has banana.)
KINDS = {
    "aminoacid", "bone", "muscle", "liqueur", "spice", "vegetable", "fruit",
    "sauce", "soup", "candy", "cocktail", "cheese", "beer", "wine", "pasta",
    "dessert", "dance", "gemstone", "mineral", "videogameconsole", "tank",
    "firearm", "sport", "olympicsport", "cardgame", "boardgame", "chessopening",
    "programminglanguage", "operatingsystem", "currency", "color", "deity",
    "greekdeity", "mythcreature", "disease", "protein", "letter", "font",
}
# Lists of direct instances only (subclasses of these reach odd places).
DIRECT = {"country", "racehorse"}
# Items need Wikipedia articles in this many languages (default 2).
MIN_SITELINKS = {name: 1 for name in (
    "country", "city", "element", "language", "deity", "constellation",
    "pokemon", "dogbreed", "catbreed", "cocktail", "cheese", "usstate",
    "aminoacid", "planet", "chessopening", "racehorse", "pope", "romanemperor",
    "pharaoh", "uspresident", "usvicepresident", "ukprimeminister",
    "historicalcountry")}

# @country is the countries of today: those with an ISO 3166 code or in the
# UN, and England, Scotland, Wales, Northern Ireland and Kosovo. The rest of
# Wikidata's countries (historical ones, and the odd province or dynasty it
# calls a country) are @historicalcountry.
# (Some historical ones still have their old codes or UN membership.)
UN = "Q1065"
HISTORICAL_COUNTRY = "Q3024240"
# (And "China", Q29520: the country is "People's Republic of China", Q148.)
COUNTRIES_TOO = {"Q21", "Q22", "Q25", "Q26", "Q1246", "Q29520"}


def country_today(qid, facts):
    return ("P297" in facts or UN in facts.get("P463", ()) or qid in COUNTRIES_TOO) and \
        HISTORICAL_COUNTRY not in facts.get("P31", ())


# Countries have many other names in Wikidata, most of them in other
# languages ("Nihon-koku"), codes ("TZA") or old ones ("Ngola"). @country
# has the name, its full forms in English ("Kingdom of Belgium") and these
# other English names; the rest are in @country:aka.
STATE_WORDS = set("""
    the of and republic kingdom state states federal federation federative
    democratic peoples people's islamic united union commonwealth principality
    grand duchy socialist arab islands island independent plurinational
    bolivarian co operative cooperative federated sultanate emirates nation
    oriental eastern popular dominion realm
""".split())
COUNTRY_NAMES = """
    China|Holland|Burma|Britain|Great Britain|UK|U.K.|USA|U.S.A.|US|U.S.|America|
    Czechia|Ivory Coast|Côte d'Ivoire|East Timor|Swaziland|Macedonia|Cape Verde|
    Cabo Verde|Congo|Vatican|Holy See|Türkiye|Turkey|UAE|Emirates|Saudi|DRC|
    DR Congo|Congo-Kinshasa|Congo-Brazzaville|Bosnia|Gambia|Bahamas|Myanmar|
    Eswatini|Timor-Leste|South Korea|North Korea|Korea|Micronesia|Laos|Vietnam|
    Viet Nam|Russia|Moldova|Syria|Iran|Brunei|Tanzania|Bolivia|Venezuela|
    Palestine|Taiwan|Sao Tome|St Lucia|St Kitts|St Vincent|Nevis|Trinidad|Tobago|
    Antigua|Barbuda|Herzegovina|Guinea-Bissau"""
COUNTRY_NAMES_NORM = {normalize(n) for n in COUNTRY_NAMES.split("|")}


def country_name(label, alias):
    other, name = normalize(alias), normalize(label).split()
    if not other:
        return False
    if other in COUNTRY_NAMES_NORM:
        return True
    words = other.split()
    return set(name) - {"the"} <= set(words) and \
        all(w in STATE_WORDS or w in name for w in words)


# People and characters are listed by their name and the aliases that are
# that name written out more or less fully ("Christopher Pine" for Chris
# Pine): the alias ends with the same word (or has the whole of a one-word
# name) and doesn't start with a title the name doesn't. Their other aliases
# (nicknames like "Austrian Oak", birth names, "Saint Martin" for Martin of
# Tours, other spellings) are only in @NAME:aka and @aka.
HUMAN = "Q5"
# (Pokémon too: their other names are mostly the Japanese ones, "Gangar".)
PERSONAL_CATS = {"character", "pokemon", "pokemonspecies"}
NAME_TITLES = set("""
    the sir dame lord lady saint st san santa sankt king queen pope prince
    princess emperor empress duke duchess count countess baron baroness dr mr
    mrs ms miss general captain president father brother sister blessed
""".split())
NAME_SUFFIXES = {"jr", "sr", "ii", "iii", "iv"}


def name_words(text):
    words = normalize(text).split()
    while len(words) > 1 and words[-1] in NAME_SUFFIXES:
        words.pop()
    return words


def same_name(label, alias):
    name, other = name_words(label), name_words(alias)
    if not name or not other:
        return False
    if other[0] in NAME_TITLES and other[0] != name[0]:
        return False
    return other[-1] == name[-1] or (len(name) == 1 and name[0] in other)

# Big classes that aren't lists after all. Wikimedia's own pages, classes of
# classes and abstractions ("occurrence", "aspect of history"):
NOT_LISTS = re.compile(r"^(wikimedia|typeof|classof|grouporclassof|groupof|aspect|"
                       r"listof|listsof|firstorder|secondorder|metaclass)|"
                       r"(ofanarea|bycountryorregion|inageographicregion)$")
ABSTRACT = set("""
    occurrence system groupofhumans product document process activity
    humanactivity economicactivity plan name concept productcategory position
    collection term phenomenon physicalphenomenon role list
    classificationscheme versioneditionortranslation quality method rule
    service formerentity timeline chronicle text policy project technique
    material incident meeting specializedterm legaltermorlegalconcept
    mathematicalconcept physicalquantity title bibliography catalog
    filmography discography proposedentity proposal abandonedentity area
    division order theory function formula principle hypothesis word synonym
    article technology culture tradition point fieldofwork mixture gap
    culturaldepiction administrativeterritorialentitytype weapontype
    watercrafttype softwarecategory structuralclassofchemicalentities
    """.split())
# And the local government units and settlements of single countries
# (@villageofpoland, @kecamatan, @townshipofiowa): any class under these,
# but for KEEP_PLACES. (@city, @town, @village... are curated.)
PLACE_ROOTS = ["Q56061", "Q486972"]  # administrative territorial entity, human settlement
KEEP_PLACES = set("""
    comuneofitaly communeoffrance departmentoffrance provinceofitaly
    areaoflondon ghosttown skiresort seasideresort spatown markettown
    kibbutz polis romancity hanseaticcity portcity concentrationcamp
    naziconcentrationcamp hillfort castrum citadel convent
    easternorthodoxmonastery cistercianmonastery benedictineabbey
    carthusianmonastery monasteryruins priory historicalregion protectedarea
    naturereserve naturepark statepark biospherereserve wildliferefuge
    nationalwildliferefuge remarkabletree militaryinstallation fortification
    fort fortress militarybase airbase navalbase barracks castleruin
    japanesecastle motteandbaileycastle towerhouse fortifiedtower citywalls
    defensivewall citygate watchtower observationtower kingdom duchy
    principality princelystate countship barony realm colony romanprovince
    wineproducingregion americanviticulturalarea diocese titularsee
    militaryacademy disputedterritory
    """.split())

# Living things, from the tree of life (parent taxon, P171): list name ->
# scientific names of the taxa it has everything under (but for those in
# TAXA_EXCEPT). Taxa are in these lists if they have an English name, or
# articles in TAXA_FAMOUS Wikipedias ("Tyrannosaurus"); these lists also
# take qualifiers for the taxa above them (@bird:corvid, @mammal:primate).
TAXA = {
    "animal": ["Animalia"], "mammal": ["Mammalia"], "bird": ["Aves"],
    "reptile": ["Reptilia"], "amphibian": ["Amphibia"],
    "fish": ["Actinopterygii", "Chondrichthyes", "Myxini", "Petromyzontiformes",
             "Dipnoi", "Actinistia"],
    "insect": ["Insecta"], "arachnid": ["Arachnida"], "spider": ["Araneae"],
    "crustacean": ["Crustacea"], "mollusk": ["Mollusca"], "snake": ["Serpentes"],
    "lizard": ["Lacertilia"], "turtle": ["Testudines"], "frog": ["Anura"],
    "shark": ["Selachimorpha"], "cetacean": ["Cetacea"], "primate": ["Primates"],
    "rodent": ["Rodentia"], "bat": ["Chiroptera"], "carnivore": ["Carnivora"],
    "felid": ["Felidae"], "canid": ["Canidae"], "beetle": ["Coleoptera"],
    "ant": ["Formicidae"], "bee": ["Anthophila"], "dinosaur": ["Dinosauria"],
    "plant": ["Plantae"], "fungus": ["Fungi"], "bacterium": ["Bacteria"],
}
# (Birds are dinosaurs, so reptiles too, as Wikidata has it.)
TAXA_EXCEPT = {"dinosaur": ["Aves"], "reptile": ["Aves"], "fish": ["Tetrapoda"]}
TAXA_FAMOUS = 10
# Taxon ranks whose English names are kinds (species), not groups ("crows").
SPECIES_RANKS = {"Q7432", "Q68947", "Q767728", "Q630771"}  # species, subspecies, variety, form

# Lists of codes, by the property they're in (text): "elementsymbol" has
# "Fe". (US state codes are the end of their ISO 3166-2 codes: "US-CA".)
CODES = {
    "elementsymbol": ["P246"], "countrycode": ["P297"], "countrycode3": ["P298"],
    "ioccode": ["P984"], "airportcode": ["P238"], "icaocode": ["P239"],
    "airlinecode": ["P229"], "currencycode": ["P498"], "ticker": ["P249"],
    "languagecode": ["P218"], "languagecode3": ["P219", "P220"],
}
US_STATE = "Q35657"

# Facts used as qualifiers, and how their values are named.
ITEM_FACTS = ["P31", "P106", "P27", "P21", "P17", "P495", "P131", "P136", "P1080",
              "P1441", "P179", "P361", "P50", "P57", "P86", "P161", "P175", "P176",
              "P39", "P54", "P463", "P1303", "P166", "P140", "P30", "P118", "P641"]
COUNTRY_FACTS = {"P27", "P17", "P495"}
GENDER_WORDS = {"Q6581097": ["male", "man", "men"], "Q6581072": ["female", "woman", "women"]}
STOP = {"of", "the", "a", "an", "in", "and", "type", "class", "species", "kind"}
SYMBOLS = set("+#*=/\\@^~<>|%$\n")


def decade(year):
    return "%ds" % (year // 10 * 10)


def parse_facts(field):
    facts = {}
    for part in field.split(";") if field else ():
        prop, _, values = part.partition(":")
        facts.setdefault(prop, []).extend(values.split(",") if values else [])
    return facts


def qnum(q):
    return int(q[1:]) if q.startswith("Q") and q[1:].isdigit() else None


def load_views(path):
    # Page views by Q number, from QRank's qrank.csv(.gz): "Q42,1234567".
    views = array.array("I")
    with (gzip.open if path.endswith(".gz") else open)(path, "rt") as f:
        for line in f:
            q, _, v = line.partition(",")
            if not q.startswith("Q") or not q[1:].isdigit():
                continue
            n = int(q[1:])
            if n >= len(views):
                views.frombytes(bytes(4 * (n + 1 - len(views) + (1 << 20))))
            views[n] = min(int(v), 0xFFFFFFFF)
    return views


def lines(path, kind):
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith(kind):
                yield line.rstrip("\n").split("\t")


def taxon_ancestors(parents, n, limit=300):
    """The taxa above taxon n (Q number), from parent taxon lines."""
    seen, stack = set(), [n]
    while stack and len(seen) < limit:
        p = parents.get(stack.pop())
        if p is None:
            continue
        for a in (p if isinstance(p, tuple) else (p,)):
            if a not in seen:
                seen.add(a)
                stack.append(a)
    return seen


def taxon_names(facts, words):
    """A taxon's English names (P1843): as they are for species, and in the
    singular too for groups ("crows" and "crow" for the genus Corvus)."""
    out = []
    for nm in facts.get("P1843", ()):
        nm = " ".join(nm.split())
        if not nm or nm in out:
            continue
        out.append(nm)
        if not SPECIES_RANKS.intersection(facts.get("P105", ())):
            single = singular_name(nm, words)
            if single not in out:
                out.append(single)
    return out


def looks_scientific(name, scientific):
    """A name that's a scientific name, not an English one: the taxon's own
    ("Corvus") or a binomial ("Panthera leo")."""
    if normalize(name) in scientific:
        return True
    words = name.split()
    return len(words) >= 2 and words[0][:1].isupper() and words[0][1:].islower() and \
        all(w.islower() for w in words[1:])


def singular_name(name, words):
    """English names of groups are plural ("crows", "true finches"): the
    singular when its last word is a word."""
    if not name.endswith("s") or name.endswith("ss"):
        return name
    for cut, add in (("ies", "y"), ("es", ""), ("s", "")):
        if name.endswith(cut):
            single = name[:-len(cut)] + add
            last = single.split()[-1].lower() if single.split() else ""
            if last in words:
                return single
    return name


def descendants(children, roots, max_depth=6, max_size=50000):
    seen, frontier = set(roots), list(roots)
    for _ in range(max_depth):
        nxt = []
        for c in frontier:
            for kid in children.get(c, ()):
                if kid not in seen:
                    seen.add(kid)
                    nxt.append(kid)
        if len(seen) > max_size:
            break
        frontier = nxt
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("items", help="output of extract-wikidata -i")
    parser.add_argument("outdir")
    parser.add_argument("--min-class", type=int, default=100,
                        help="classes with this many items become lists too")
    parser.add_argument("--max-auto", type=int, default=200000,
                        help="classes with more items than this aren't lists")
    parser.add_argument("--common-words", help="word.txt (from make-lists.py): "
                        "aliases that are just a word are left out of lists")
    parser.add_argument("--wikidata-sitelinks", type=int, default=2,
                        help="@wikidata has the items with articles in this many "
                        "Wikipedias (all of them would be a 26M-name list)")
    parser.add_argument("--qrank", help="qrank.csv.gz (qrank.toolforge.org): page "
                        "views of each item, to say how well known items are "
                        "(otherwise it's only how many Wikipedias cover them)")
    args = parser.parse_args()
    views = load_views(args.qrank) if args.qrank else None
    os.makedirs(os.path.join(args.outdir, "lists"), exist_ok=True)
    log = lambda *a: print(*a, file=sys.stderr, flush=True)
    common = set()
    if args.common_words:
        with open(args.common_words, encoding="utf-8") as f:
            common = {w.strip().lower() for w in f if " " not in w.strip()}

    # Pass 1: the class tree, how many notable items each class has, and
    # which items facts point to (whose names become qualifiers).
    children = collections.defaultdict(list)
    for _, qid, parents in lines(args.items, "S\t"):
        for p in parents.split(","):
            children[p].append(qid)
    # The tree of life: parent taxa by Q number (one, or a tuple of them).
    # The taxa above others are named by facts too (as qualifiers).
    taxon_parents = {}
    wanted = set()
    for _, qid, parents in lines(args.items, "T\t"):
        ps = tuple(n for n in map(qnum, parents.split(",")) if n is not None)
        if ps:
            taxon_parents[qnum(qid)] = ps[0] if len(ps) == 1 else ps
            wanted.update(ps)
    log("pass 0: %d taxa" % len(taxon_parents))
    scientific = {s for names in list(TAXA.values()) + list(TAXA_EXCEPT.values())
                  for s in names}
    taxon_ids = collections.defaultdict(list)  # scientific name -> [(sitelinks, n)]
    counts = collections.Counter()
    digits = collections.Counter()
    for f in lines(args.items, "I\t"):
        qid, sitelinks, desc, names, facts = f[1], int(f[2]), f[3], f[4], parse_facts(f[5])
        for s in facts.get("P225", ()):
            if s in scientific:
                taxon_ids[s].append((sitelinks, qnum(qid)))
        for prop in ITEM_FACTS:
            for v in facts.get(prop, ()):
                n = qnum(v)
                if n is not None:
                    wanted.add(n)
        if sitelinks >= 2:
            first = names.split("|")[0]
            for c in facts.get("P31", ()):
                counts[c] += 1
                if any(ch.isdigit() for ch in first):
                    digits[c] += 1
    log("pass 1: %d classes with items, %d items named by facts" % (len(counts), len(wanted)))
    def taxon(s):
        return max(taxon_ids[s])[1] if taxon_ids.get(s) else None
    taxa_roots, taxa_except = {}, {}
    for name, sci in TAXA.items():
        taxa_roots[name] = {taxon(s) for s in sci} - {None}
        taxa_except[name] = {taxon(s) for s in TAXA_EXCEPT.get(name, ())} - {None}
        if not taxa_roots[name]:
            log("warning: no taxon %s for @%s" % (", ".join(sci), name))

    # Pass 2: names (and demonyms, superclasses) of those items.
    value_names = {}
    demonyms = collections.defaultdict(list)
    parents_of = collections.defaultdict(list)
    for _, qid, ps in lines(args.items, "S\t"):
        n = qnum(qid)
        if n in wanted:
            parents_of[n] = ps.split(",")
    # (Also the classes above those, whose words qualifiers leave out.)
    parent_set = {qnum(p) for ps in parents_of.values() for p in ps}
    continents = {}  # country -> its continents (for its people and places)
    for f in lines(args.items, "I\t"):
        n = qnum(f[1])
        if n not in wanted and n not in parent_set:
            continue
        facts = parse_facts(f[5])
        value_names[n] = f[4].split("|") + taxon_names(facts, common)
        demonyms[n] = facts.get("P1549", [])
        # (Countries have ISO codes. Only the first continent: the US is in
        # Oceania and Asia too, by its islands, but its actors aren't.)
        if facts.get("P30") and "P297" in facts:
            continents[n] = facts["P30"][:1]
    log("pass 2: names of %d items" % len(value_names))

    # The categories: curated, then big classes by their label.
    categories = {}  # name -> (set of classes, is occupation, min sitelinks)
    for name, roots in CLASSES.items():
        classes = set(roots) if name in DIRECT else descendants(children, roots)
        categories[name] = (classes, False, MIN_SITELINKS.get(name, 2))
    for name, roots in OCCUPATIONS.items():
        categories[name] = (descendants(children, roots), True, MIN_SITELINKS.get(name, 2))
    for name in POSITIONS:
        categories[name] = (set(), False, MIN_SITELINKS.get(name, 2))
    for name in TAXA:
        categories[name] = (set(), False, 0)
    # (Wikidata's countries that aren't countries today; see country_today.)
    categories["historicalcountry"] = (set(), False, MIN_SITELINKS["historicalcountry"])
    curated = list(CLASSES.items()) + list(OCCUPATIONS.items()) + list(POSITIONS.items())
    # (Classes the curated lists start from aren't listed again by label.)
    curated_roots = {r for _, roots in curated for r in roots}
    auto = set()
    labels = {}  # (for categories.tsv, to check the curated ids)
    for name, roots in curated:
        labels[name] = " / ".join((value_names.get(qnum(r)) or ["?"])[0] for r in roots)
    for name, sci in TAXA.items():
        labels[name] = " / ".join(sci)
    labels["historicalcountry"] = "historical country"
    places = descendants(children, PLACE_ROOTS, max_depth=8, max_size=10 ** 8)
    pruned = []
    for c, k in counts.most_common():
        if k < args.min_class:
            break
        if digits[c] > k / 2 or c in curated_roots:  # (catalog numbers...)
            continue
        n = qnum(c)
        names = value_names.get(n)
        if not names:
            continue
        name = squash(names[0])
        if not name or not name.isalnum() or name in categories or len(name) > 40:
            continue
        if NOT_LISTS.search(name) or name in ABSTRACT or (c in places and name not in KEEP_PLACES):
            pruned.append(name)
            continue
        categories[name] = (descendants(children, [c], max_depth=3, max_size=5000), False, 2)
        labels[name] = names[0]
        auto.add(name)
    log("%d categories (%d curated), %d classes left out" % (
        len(categories), len(curated), len(pruned)))
    by_class = collections.defaultdict(list)
    by_job = collections.defaultdict(list)
    for name, (classes, job, _) in categories.items():
        for c in classes:
            (by_job if job else by_class)[c].append(name)
    for name, roots in EXTRA_OCCUPATIONS.items():
        for c in descendants(children, roots):
            by_job[c].append(name)
    by_position = collections.defaultdict(list)  # P39 value -> lists
    for name, roots in POSITIONS.items():
        for c in descendants(children, roots):
            by_position[c].append(name)
    by_genre = collections.defaultdict(list)  # P136 value -> lists
    for name, roots in GENRES.items():
        for c in descendants(children, roots):
            by_genre[c].append(name)
    stage_works = descendants(children, STAGE_WORKS)
    by_kind = collections.defaultdict(list)  # class -> lists it's a kind for
    for name in KINDS:
        for c in categories[name][0] - set(CLASSES[name]):
            by_kind[c].append(name)

    # Qualifiers: words -> fact keys ("P27:Q30", "y:1990s", ...).
    qualifiers = collections.defaultdict(set)
    def name_words(n):
        out = set()
        for nm in value_names.get(n, ())[:6]:
            w = squash(nm)
            if w and w.isalnum() and len(w) <= 40:
                out.add(w)
        return out
    for n in value_names:
        if n not in wanted:
            continue
        q = "Q%d" % n
        words = name_words(n)
        # Classes also by their label without their superclasses' words
        # ("grass-type Pokémon" under "Pokémon species" is "grass").
        drop = set(STOP)
        for p in parents_of.get(n, ()):
            for nm in value_names.get(qnum(p), ())[:1]:
                drop.update(normalize(nm).split())
        for nm in value_names[n][:1]:
            short = "".join(w for w in normalize(nm).split() if w not in drop)
            if short and short.isalnum():
                words.add(short)
        for d in demonyms.get(n, ()):
            w = squash(d)
            if w:
                words.add(w)
        for w in GENDER_WORDS.get(q, ()):
            words.add(w)
        for w in words:
            qualifiers[w].add("Q:" + q)  # (any fact pointing at q)

    # Pass 3: write category entries, the item database and the lookup.
    entries_path = os.path.join(args.outdir, "entries.tsv")
    lookup_path = os.path.join(args.outdir, "lookup.unsorted")
    names_blob = open(os.path.join(args.outdir, "itemdb.names"), "wb")
    names_off = array.array("Q", [0])
    fame = array.array("f")
    keys = {}
    postings = []
    def key_id(k):
        if k not in keys:
            keys[k] = len(postings)
            postings.append(array.array("I"))
        return keys[k]
    codes = collections.defaultdict(set)
    with_aka = 0  # (items with aka names)
    all_roots = set().union(*taxa_roots.values())
    with open(entries_path, "w", encoding="utf-8") as entries, \
         open(lookup_path, "w", encoding="utf-8") as lookup, \
         open(os.path.join(args.outdir, "lists", "wikidata.txt"), "w",
              encoding="utf-8") as everything:
        for f in lines(args.items, "I\t"):
            qid, sitelinks, desc, names, facts = f[1], int(f[2]), f[3], f[4].split("|"), parse_facts(f[5])
            for name, props in CODES.items():
                for p in props:
                    # (Not numbers: tickers in Tokyo are "7974".)
                    codes[name].update(v for v in facts.get(p, ())
                                       if any(c.isalpha() for c in v))
            if US_STATE in facts.get("P31", ()):
                codes["usstatecode"].update(v[3:] for v in facts.get("P300", ())
                                            if v.startswith("US-") and len(v) == 5)
            # Living things: in the lists of the taxa above them, if they
            # have an English name (or are famous by their scientific one).
            q = qnum(qid)
            taxa_cats, above = set(), ()
            if q in taxon_parents:
                above = taxon_ancestors(taxon_parents, q)
                if above & all_roots:
                    english = taxon_names(facts, common)
                    sci = {normalize(s) for s in facts.get("P225", ())}
                    if english or sitelinks >= TAXA_FAMOUS or \
                            any(not looks_scientific(nm, sci) for nm in names if nm):
                        taxa_cats = {name for name, roots in taxa_roots.items()
                                     if above & roots and not above & taxa_except[name]}
                    if english and not SPECIES_RANKS.intersection(facts.get("P105", ())):
                        # (Groups by their name in the singular: "crow", not "crows".)
                        english = [nm for nm in english
                                   if singular_name(nm, common) == nm]
                    names = names + [nm for nm in english if nm not in names]
            names = [n for n in names if n and not SYMBOLS.intersection(n)]
            if not names:
                continue
            # @wikidata: anything notable enough. (Longer names are mostly
            # titles of papers and such, which no index phrase is.)
            if sitelinks >= args.wikidata_sitelinks:
                for nm in names:
                    if len(nm) <= 40:
                        everything.write(nm + "\n")
            cats = set()
            for c in facts.get("P31", ()):
                cats.update(by_class.get(c, ()))
            for c in facts.get("P106", ()):
                cats.update(by_job.get(c, ()))
            for c in facts.get("P39", ()):
                cats.update(by_position.get(c, ()))
            if any(c in stage_works for c in facts.get("P31", ())):
                for c in facts.get("P136", ()):
                    cats.update(by_genre.get(c, ()))
            cats.update(by_kind.get(qid, ()))
            cats.update(taxa_cats)
            if "country" in cats and not country_today(qid, facts):
                cats.discard("country")
                cats.add("historicalcountry")
            cats = {c for c in cats if sitelinks >= categories[c][2]}
            # Lookup: every name of every item, with its categories.
            cat_text = ",".join(sorted(cats))
            seen = set()
            for nm in names:
                norm = normalize(nm)
                if norm and norm not in seen:
                    seen.add(norm)
                    lookup.write("%s\t%s\t%s\t%s\t%s\n" % (norm, qid, names[0], desc, cat_text))
            if not cats:
                continue
            # Category entries: the label, and aliases that aren't just a word
            # (and for people and characters, that are their name: see
            # same_name). The rest are only in @NAME:aka and @aka.
            # (Living things are by their English names, "lion" too.)
            if taxa_cats:
                listed, aka = names, []
            elif "country" in cats:
                listed = names[:1] + [n for n in names[1:] if country_name(names[0], n)]
                aka = [n for n in names[1:] if n not in listed]
            else:
                personal = HUMAN in facts.get("P31", ()) or bool(cats & PERSONAL_CATS)
                listed = names[:1] + [
                    n for n in names[1:] if (" " in n or n.lower() not in common) and
                    (not personal or same_name(names[0], n))]
                aka = [n for n in names[1:] if n not in listed]
            for c in cats:
                for nm in listed:
                    entries.write("%s\t%s\n" % (c, nm))
            for nm in aka:
                entries.write("aka\t%s\n" % nm)
            # Item database.
            item = len(names_off) - 1
            # (One per line; the aka names after the others, marked "+",
            # which find-expr leaves out unless the list says :aka.)
            norms = []
            for nm in listed:
                norm = normalize(nm)
                if norm and norm not in norms and len(norm) <= 100:
                    norms.append(norm)
            akas = []
            for nm in aka:
                norm = normalize(nm)
                if norm and norm not in norms and norm not in akas and len(norm) <= 100:
                    akas.append(norm)
            if akas:
                with_aka += 1
            names_blob.write(("\n".join(norms + ["+" + a for a in akas]) + "\n").encode("utf-8"))
            names_off.append(names_blob.tell())
            # How well known the item is: mostly how many Wikipedias have it
            # (what lasts), and how much it's read (which also tells apart
            # the many items a few Wikipedias have, but follows the news).
            q = qnum(qid)
            read = views[q] if views is not None and q < len(views) else 0
            fame.append(sitelinks * sitelinks * math.sqrt(max(read, 1)))
            item_keys = {"cat:" + c for c in cats}
            for prop in ITEM_FACTS:
                for v in facts.get(prop, ()):
                    item_keys.add("Q:" + v)
            # Where in the world, from the country (@actor:asian, @city:europe).
            for prop in COUNTRY_FACTS:
                for v in facts.get(prop, ()):
                    for c in continents.get(qnum(v), ()):
                        item_keys.add("Q:" + c)
            if taxa_cats:  # (the taxa above: @bird:corvid)
                for a in above:
                    item_keys.add("Q:Q%d" % a)
            for prop, prefix in (("P577", "y"), ("P571", "y"), ("P569", "born"), ("P570", "died")):
                for v in facts.get(prop, ()):
                    if v.isdigit():
                        y = int(v)
                        item_keys.add("%s:%s" % (prefix, decade(y)))
                        if prefix == "y":
                            item_keys.add("y:%d" % y)
            for k in item_keys:
                postings[key_id(k)].append(item)
    names_blob.close()
    log("pass 3: %d items in categories, %d keys" % (len(names_off) - 1, len(keys)))

    # Classes so general they'd take most of the space and be no use
    # ("geographic location", "work", "organization") aren't lists after all.
    def size(name):
        k = keys.get("cat:" + name)
        return len(postings[k]) if k is not None else 0
    drop = {name for name in auto if size(name) > args.max_auto}
    log("dropping %d general categories" % len(drop))
    for name in drop:
        del categories[name]

    # Qualifier words for dates.
    for k in keys:
        if k.startswith("y:"):
            qualifiers[k[2:]].add(k)
        elif k.startswith("born:") or k.startswith("died:"):
            qualifiers[k.replace(":", "")].add(k)

    # itemdb.bin: see item-db.h. ("aka" is find-expr's own qualifier.)
    qualifiers.pop("aka", None)
    aliases = []  # (word, [key ids])
    for w, ks in qualifiers.items():
        ids = sorted(keys[k] for k in ks if k in keys)
        if ids:
            aliases.append((w.encode("utf-8"), ids))
    for name in categories:
        k = "cat:" + name
        if k in keys:
            aliases.append((("cat:" + name).encode("utf-8"), [keys[k]]))
    aliases.sort()
    write_itemdb(os.path.join(args.outdir, "itemdb.bin"),
                 os.path.join(args.outdir, "itemdb.names"), names_off, postings, aliases,
                 fame)
    os.remove(os.path.join(args.outdir, "itemdb.names"))

    # Suggestions: qualifier words by how many items they cover.
    suggest = [(w, sum(len(postings[i]) for i in ids)) for w, ids in aliases
               if not w.startswith(b"cat:")] + [(b"aka", with_aka)]
    with open(os.path.join(args.outdir, "qualifiers.tsv"), "w", encoding="utf-8") as f:
        for w, n in sorted(suggest):
            f.write("%s\t%d\n" % (w.decode(), n))
    with open(os.path.join(args.outdir, "categories.tsv"), "w", encoding="utf-8") as f:
        for name in sorted(categories):
            k = keys.get("cat:" + name)
            f.write("%s\t%d\t%s\n" % (name, len(postings[k]) if k is not None else 0,
                                      labels.get(name, "")))

    # Category lists, one text file each, and the codes.
    split_entries(entries_path, os.path.join(args.outdir, "lists"), set(categories) | {"aka"})
    for name, values in codes.items():
        with open(os.path.join(args.outdir, "lists", name + ".txt"), "w", encoding="utf-8") as f:
            for v in sorted(values):
                if not SYMBOLS.intersection(v):
                    f.write(v + "\n")
        log("@%s: %d codes" % (name, len(values)))
    os.remove(entries_path)
    sort_file(lookup_path, os.path.join(args.outdir, "lookup.tsv"), args.outdir)
    os.remove(lookup_path)
    log("done")


def write_itemdb(path, names_path, names_off, postings, aliases, fame):
    """itemdb.bin (see item-db.h): "NMITEMS2", the counts of items, keys and
    aliases, the offsets of nine sections (each 8-byte aligned), then the
    sections: name offsets (uint64 per item + 1), names (each item's names,
    one per line), posting offsets (uint64 per key + 1), postings (uint32
    item numbers, sorted, per key), alias offsets (uint64 per alias + 1),
    aliases (sorted strings), alias value offsets (uint64 per alias + 1),
    alias values (uint32 key numbers) and how well known each item is (a
    float per item)."""
    n_items, n_keys, n_aliases = len(names_off) - 1, len(postings), len(aliases)
    post_off = array.array("Q", [0])
    for p in postings:
        post_off.append(post_off[-1] + len(p))
    alias_off, alias_val_off = array.array("Q", [0]), array.array("Q", [0])
    blob, vals = bytearray(), array.array("I")
    for w, ids in aliases:
        blob += w
        alias_off.append(len(blob))
        vals.extend(ids)
        alias_val_off.append(len(vals))
    sizes = [8 * (n_items + 1), os.path.getsize(names_path), 8 * (n_keys + 1),
             4 * post_off[-1], 8 * (n_aliases + 1), len(blob), 8 * (n_aliases + 1),
             4 * len(vals), 4 * n_items]
    header = 8 + 3 * 8 + 9 * 8
    offsets, pos = [], header
    for size in sizes:
        offsets.append(pos)
        pos += size
        pos += (-pos) % 8
    with open(path + ".tmp", "wb") as f:
        f.write(b"NMITEMS2")
        f.write(struct.pack("<3Q", n_items, n_keys, n_aliases))
        f.write(struct.pack("<9Q", *offsets))
        def section(i):
            f.write(b"\0" * (offsets[i] - f.tell()))
            assert f.tell() == offsets[i]
        section(0); names_off.tofile(f)
        section(1)
        with open(names_path, "rb") as nb:
            while True:
                chunk = nb.read(1 << 24)
                if not chunk:
                    break
                f.write(chunk)
        section(2); post_off.tofile(f)
        section(3)
        for p in postings:
            p.tofile(f)
        section(4); alias_off.tofile(f)
        section(5); f.write(blob)
        section(6); alias_val_off.tofile(f)
        section(7); vals.tofile(f)
        section(8); fame.tofile(f)
    os.replace(path + ".tmp", path)


def split_entries(path, outdir, wanted):
    # (Sorted by category first, so each list is written in one go.)
    sorted_path = path + ".sorted"
    sort_file(path, sorted_path, os.path.dirname(path), key="1,1")
    current, out = None, None
    with open(sorted_path, encoding="utf-8") as f:
        for line in f:
            cat, _, name = line.rstrip("\n").partition("\t")
            if cat not in wanted:
                continue
            if cat != current:
                if out:
                    out.close()
                current = cat
                out = open(os.path.join(outdir, cat + ".txt"), "w", encoding="utf-8")
            out.write(name + "\n")
    if out:
        out.close()
    os.remove(sorted_path)


def sort_file(src, dst, tmpdir, key="1,1"):
    env = dict(os.environ, LC_ALL="C")
    subprocess.run(["sort", "-t", "\t", "-k", key, "-S", "2G", "-T", tmpdir,
                    "-o", dst, src], check=True, env=env)


if __name__ == "__main__":
    main()
