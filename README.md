# A3PL Core API - Documentation

## Introduction

**A3PL Core API** est une DLL native pour ArmA 3 qui permet de créer un pont de communication bidirectionnel entre un serveur web (PHP, Node.js, etc.) et les scripts SQF du jeu.

### Cas d'usage

- Synchroniser des données entre un site web et le serveur de jeu
- Déclencher des actions en jeu depuis une interface web (ex: validation de budget, gestion de joueurs)
- Permettre au jeu d'interroger une API externe (ex: récupérer des données utilisateur)

---

## Architecture

```
┌─────────────────────┐                      ┌─────────────────────┐
│    Serveur Web      │                      │    Serveur ArmA 3   │
│    (PHP/Node.js)    │                      │                     │
│                     │   HTTP (port 5080)   │   ┌─────────────┐   │
│  POST/GET Request   │ ──────────────────►  │   │ A3PL_Core   │   │
│                     │                      │   │    .dll     │   │
│                     │  ◄────────────────── │   └──────┬──────┘   │
│   JSON Response     │   JSON Response      │          │          │
│                     │                      │          │ Callback │
└─────────────────────┘                      │          ▼          │
                                             │   ┌─────────────┐   │
                                             │   │ Script SQF  │   │
                                             │   └─────────────┘   │
                                             └─────────────────────┘
```

---

## Installation

### 1. Fichiers requis

Placez les fichiers suivants dans le dossier racine de votre serveur ArmA 3 :

```
@VotreMod/
├── A3PL_Core.dll          # La DLL principale
└── A3PL_conf.ini          # Fichier de configuration
```

### 2. Configuration

Editez le fichier `A3PL_conf.ini` :

```ini
## Token d'authentification pour les requetes HTTP
[Token]
VOTRE_TOKEN_SECRET_ICI

## Port du serveur HTTP
[Port]
5080

## Fonctions accessibles sans token (une par ligne)
[NoToken_Functions]
```

| Parametre | Description |
|-----------|-------------|
| `[Token]` | Token secret pour authentifier les requetes HTTP |
| `[Port]` | Port d'ecoute du serveur HTTP (defaut: 5080) |
| `[NoToken_Functions]` | Liste des fonctions accessibles sans token (une par ligne) |

### 3. Ouvrir le port

Assurez-vous que le port configuré (par défaut 5080) est ouvert dans votre pare-feu et accessible depuis votre serveur web.

---

## Utilisation cote SQF

### Demarrer le serveur API

```sqf
// Au demarrage de la mission
"A3PL_Core" callExtension "A3PL_API_Start";
```

### Arreter le serveur API

```sqf
"A3PL_Core" callExtension "A3PL_API_Stop";
```

### Verifier le statut

```sqf
private _status = "A3PL_Core" callExtension "A3PL_API_GetServerStatus";
// Retourne "STARTED" ou "STOPPED"
```

---

## Communication Web vers SQF

Quand votre serveur web envoie une requete HTTP a la DLL, celle-ci declenche un **callback SQF**.

### Format de la requete HTTP

| Header      | Description                        | Obligatoire |
|-------------|-----------------------------------|-------------|
| `Token`     | Token d'authentification          | Oui*        |
| `Function`  | Nom de la fonction a appeler      | Oui         |
| `Arguments` | Arguments JSON (tableau)          | Non         |
| `ToArray`   | "1" pour format tableau SQF       | Non         |

*Sauf si la fonction est listee dans `[NoToken_Functions]`

### Exemple PHP

```php
<?php
function appelA3PL($function, $arguments = [], $toArray = true) {
    $ch = curl_init('http://IP_SERVEUR_ARMA:5080/');

    curl_setopt_array($ch, [
        CURLOPT_POST           => true,
        CURLOPT_RETURNTRANSFER => true,
        CURLOPT_TIMEOUT        => 30,
        CURLOPT_HTTPHEADER     => [
            'Token: VOTRE_TOKEN_SECRET',
            'Function: ' . $function,
            'Arguments: ' . json_encode($arguments),
            'ToArray: ' . ($toArray ? '1' : '0')
        ]
    ]);

    $response = curl_exec($ch);
    $httpCode = curl_getinfo($ch, CURLINFO_HTTP_CODE);
    curl_close($ch);

    return [
        'code'     => $httpCode,
        'response' => json_decode($response, true)
    ];
}

// Exemple : Valider un budget
$result = appelA3PL('accepterBudget', [
    'budget_id' => 123,
    'montant'   => 50000,
    'faction'   => 'police'
]);
```

### Reception cote SQF

La DLL appelle automatiquement le callback `A3PL_API_CallBack_NewRequest` :

```sqf
// Definir le handler de callback (a faire une seule fois)
addMissionEventHandler ["ExtensionCallback", {
    params ["_name", "_function", "_data"];

    if (_name == "A3PL_API_CallBack_NewRequest") then {
        // _function = ID de la requete (string)
        // _data = [methode, fonction, arguments, toArray]

        private _requestId = parseNumber _function;
        private _params = parseSimpleArray _data;

        _params params ["_method", "_fnc", "_args", "_toArray"];

        // Traiter la requete
        switch (_fnc) do {
            case "accepterBudget": {
                private _arguments = parseSimpleArray _args;
                _arguments params ["_budgetId", "_montant", "_faction"];

                // Votre logique metier ici
                [_faction, _montant] call VOTRE_fnc_appliquerBudget;

                // Envoyer la reponse
                private _response = format ["[[""success"",true],[""budgetId"",%1]]", _budgetId];
                "A3PL_Core" callExtension ["A3PL_API_SendResult", [str _requestId, _response]];
            };

            case "getPlayerInfo": {
                private _arguments = parseSimpleArray _args;
                private _uid = _arguments select 0;

                // Recuperer les infos du joueur
                private _playerData = [_uid] call VOTRE_fnc_getPlayerData;

                // Repondre
                "A3PL_Core" callExtension ["A3PL_API_SendResult", [str _requestId, str _playerData]];
            };

            default {
                // Fonction inconnue
                "A3PL_Core" callExtension ["A3PL_API_SendError", [
                    str _requestId,
                    "404",
                    "Fonction inconnue",
                    str _toArray
                ]];
            };
        };
    };
}];
```

---

## Communication SQF vers Web

Le jeu peut egalement envoyer des requetes vers votre serveur web.

### Requete POST

```sqf
"A3PL_Core" callExtension ["A3PL_API_POSTRequest", [
    "votre-serveur.com",    // IP ou domaine
    "80",                   // Port
    "sauvegarderJoueur",    // Fonction
    '{"uid":"76561198xxx","money":5000}',  // Arguments JSON
    "save_001"              // ID unique pour identifier la reponse
]];
```

### Requete GET

```sqf
"A3PL_Core" callExtension ["A3PL_API_GETRequest", [
    "votre-serveur.com",    // IP ou domaine
    "80",                   // Port
    "getServerStatus",      // Fonction
    '{}',                   // Arguments JSON
    "status_001"            // ID unique
]];
```

### Reception de la reponse

```sqf
addMissionEventHandler ["ExtensionCallback", {
    params ["_name", "_function", "_data"];

    switch (_name) do {
        case "A3PL_API_CallBack_POST": {
            // _function = ID unique de la requete
            // _data = Reponse JSON du serveur

            private _requestId = _function;
            private _response = _data;

            diag_log format ["[A3PL] Reponse POST %1: %2", _requestId, _response];
        };

        case "A3PL_API_CallBack_GET": {
            private _requestId = _function;
            private _response = _data;

            diag_log format ["[A3PL] Reponse GET %1: %2", _requestId, _response];
        };

        case "A3PL_API_CallBack_Error": {
            private _requestId = _function;
            diag_log format ["[A3PL] ERREUR requete %1", _requestId];
        };
    };
}];
```

---

## Reference des commandes

### Commandes simples (callExtension)

| Commande                  | Description                          | Retour                |
|--------------------------|--------------------------------------|----------------------|
| `A3PL_API_Start`         | Demarre le serveur HTTP              | "STARTED" ou erreur  |
| `A3PL_API_Stop`          | Arrete le serveur HTTP               | "STOPPED"            |
| `A3PL_API_GetServerStatus`| Verifie si le serveur tourne        | "STARTED"/"STOPPED"  |
| `A3PL_ClearTemp`         | Vide le dossier temporaire           | "Temp dir clear"     |

### Commandes avec arguments (callExtension array)

| Commande                 | Arguments                                      | Description                           |
|-------------------------|-----------------------------------------------|---------------------------------------|
| `A3PL_API_SendResult`   | [requestId, jsonResponse]                     | Repond a une requete entrante         |
| `A3PL_API_SendError`    | [requestId, statusCode, message, toArray]     | Repond avec une erreur                |
| `A3PL_API_POSTRequest`  | [ip, port, function, args, uniqueId]          | Envoie une requete POST               |
| `A3PL_API_GETRequest`   | [ip, port, function, args, uniqueId]          | Envoie une requete GET                |
| `A3PL_API_setPort`      | [port]                                        | Change le port (avant Start)          |
| `A3PL_setCorePath`      | [path]                                        | Definit le chemin racine              |
| `A3PL_setSecretKey`     | [key]                                         | Definit la cle secrete                |

### Callbacks recus

| Callback                        | Parametres                                    | Description                    |
|--------------------------------|----------------------------------------------|--------------------------------|
| `A3PL_API_CallBack_NewRequest` | id, [method, function, arguments, toArray]   | Nouvelle requete entrante      |
| `A3PL_API_CallBack_POST`       | uniqueId, jsonResponse                       | Reponse d'une requete POST     |
| `A3PL_API_CallBack_GET`        | uniqueId, jsonResponse                       | Reponse d'une requete GET      |
| `A3PL_API_CallBack_Error`      | uniqueId, ""                                 | Erreur lors d'une requete      |

---

## Securite

### Authentification par Token

Toutes les requetes entrantes doivent inclure le header `Token` avec la valeur configuree dans `A3PL_conf.ini`, sauf pour les fonctions listees dans `[NoToken_Functions]`.

### Bonnes pratiques

1. **Token fort** : Utilisez un token long et aleatoire (32+ caracteres)
2. **HTTPS** : Si possible, placez un reverse proxy (nginx) devant pour HTTPS
3. **Pare-feu** : Limitez les IP autorisees a contacter le port API
4. **Validation** : Validez toujours les donnees recues cote SQF
5. **Timeout** : Configurez un timeout cote PHP pour eviter les blocages

---

## Exemple complet : Systeme de budget

### Cote Web (PHP)

```php
<?php
// budget_controller.php

class BudgetController {
    private $a3plToken = 'VOTRE_TOKEN_SECRET';
    private $a3plHost = 'IP_SERVEUR_ARMA';
    private $a3plPort = 5080;

    public function validerBudget($budgetId) {
        // 1. Recuperer le budget depuis la BDD
        $budget = Budget::find($budgetId);

        if (!$budget) {
            return ['error' => 'Budget non trouve'];
        }

        // 2. Envoyer la commande au serveur de jeu
        $result = $this->envoyerA3PL('appliquerBudget', [
            'budget_id' => $budget->id,
            'montant'   => $budget->montant,
            'faction'   => $budget->faction,
            'label'     => $budget->description
        ]);

        // 3. Si succes, mettre a jour le statut
        if ($result['code'] == 200 && $result['response']['success']) {
            $budget->status = 'applique';
            $budget->save();
            return ['success' => true];
        }

        return ['error' => 'Echec de l\'application en jeu'];
    }

    private function envoyerA3PL($function, $arguments) {
        $ch = curl_init("http://{$this->a3plHost}:{$this->a3plPort}/");

        curl_setopt_array($ch, [
            CURLOPT_POST           => true,
            CURLOPT_RETURNTRANSFER => true,
            CURLOPT_TIMEOUT        => 30,
            CURLOPT_HTTPHEADER     => [
                'Token: ' . $this->a3plToken,
                'Function: ' . $function,
                'Arguments: ' . json_encode($arguments),
                'ToArray: 1'
            ]
        ]);

        $response = curl_exec($ch);
        $httpCode = curl_getinfo($ch, CURLINFO_HTTP_CODE);
        curl_close($ch);

        return [
            'code'     => $httpCode,
            'response' => json_decode($response, true)
        ];
    }
}
```

### Cote Jeu (SQF)

```sqf
// fn_initA3PLApi.sqf - A appeler au demarrage de la mission

A3PL_fnc_initAPI = {
    // Demarrer le serveur API
    private _result = "A3PL_Core" callExtension "A3PL_API_Start";
    diag_log format ["[A3PL] API Server: %1", _result];

    // Configurer le handler de callbacks
    addMissionEventHandler ["ExtensionCallback", {
        params ["_name", "_function", "_data"];

        if (_name == "A3PL_API_CallBack_NewRequest") then {
            [_function, _data] call A3PL_fnc_handleRequest;
        };
    }];
};

// fn_handleRequest.sqf - Traite les requetes entrantes

A3PL_fnc_handleRequest = {
    params ["_requestIdStr", "_data"];

    private _requestId = parseNumber _requestIdStr;
    private _params = parseSimpleArray _data;
    _params params ["_method", "_fnc", "_argsStr", "_toArray"];

    diag_log format ["[A3PL] Requete %1: %2(%3)", _requestId, _fnc, _argsStr];

    switch (_fnc) do {
        case "appliquerBudget": {
            private _args = parseSimpleArray _argsStr;

            private _budgetId = _args select 0;
            private _montant = _args select 1;
            private _faction = _args select 2;
            private _label = _args select 3;

            // Appliquer le budget en jeu
            private _success = [_faction, _montant, _label] call A3PL_fnc_appliquerBudgetFaction;

            // Repondre
            private _response = format [
                "[[""success"",%1],[""budget_id"",%2],[""message"",""%3""]]",
                _success,
                _budgetId,
                if (_success) then {"Budget applique"} else {"Echec"}
            ];

            "A3PL_Core" callExtension ["A3PL_API_SendResult", [_requestIdStr, _response]];
        };

        default {
            "A3PL_Core" callExtension ["A3PL_API_SendError", [
                _requestIdStr, "404", "Fonction inconnue", str _toArray
            ]];
        };
    };
};

// fn_appliquerBudgetFaction.sqf - Logique metier

A3PL_fnc_appliquerBudgetFaction = {
    params ["_faction", "_montant", "_label"];

    // Votre logique pour appliquer le budget
    // Ex: ajouter l'argent au compte de la faction

    private _compteActuel = missionNamespace getVariable [format ["A3PL_budget_%1", _faction], 0];
    private _nouveauCompte = _compteActuel + _montant;

    missionNamespace setVariable [format ["A3PL_budget_%1", _faction], _nouveauCompte, true];

    // Log
    diag_log format ["[A3PL] Budget %1: +%2 (%3) = %4", _faction, _montant, _label, _nouveauCompte];

    // Notifier les joueurs de la faction
    {
        if (side _x == _faction) then {
            [format ["Budget: +%1$ - %2", _montant, _label]] remoteExec ["hint", _x];
        };
    } forEach allPlayers;

    true
};
```

---

## Depannage

### Le serveur ne demarre pas

1. Verifiez que le port n'est pas deja utilise
2. Verifiez les permissions administrateur
3. Consultez les logs ArmA 3 (fichier .rpt)

### Les requetes echouent avec 401

1. Verifiez que le token est correct
2. Verifiez que la fonction est dans `[NoToken_Functions]` si pas de token

### Timeout cote PHP

1. Augmentez le timeout curl
2. Verifiez que le serveur ArmA repond bien via `A3PL_API_SendResult`
3. Verifiez la connectivite reseau (ping, telnet sur le port)

### Pas de callback recu en SQF

1. Verifiez que `addMissionEventHandler ["ExtensionCallback", ...]` est bien configure
2. Verifiez que le serveur API est demarre (`A3PL_API_GetServerStatus`)

---

## Changelog

### v1.0
- Version initiale
- Serveur HTTP integre
- Communication bidirectionnelle Web <-> SQF
- Authentification par token
- Support GET et POST
