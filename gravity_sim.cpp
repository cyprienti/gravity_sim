#include <GL/glew.h>
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <vector>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <string>
#include <deque>
#include <cmath>
#include <limits>
#include <algorithm>

// ─── Shaders ──────────────────────────────────────────────────────────────────

const char* vertexShaderSource = R"glsl(
#version 330 core
layout(location=0) in vec3 aPos;
uniform mat4 model;
uniform mat4 view;
uniform mat4 projection;
out float lightIntensity;
void main() {
    gl_Position = projection * view * model * vec4(aPos, 1.0);
    vec3 worldPos = (model * vec4(aPos, 1.0)).xyz;
    vec3 normal = normalize(aPos);
    vec3 dirToCenter = normalize(-worldPos);
    lightIntensity = max(dot(normal, dirToCenter), 0.15);})glsl";

const char* fragmentShaderSource = R"glsl(
#version 330 core
in float lightIntensity;
out vec4 FragColor;
uniform vec4 objectColor;
uniform bool isGrid;
uniform bool GLOW;
void main() {
    if (isGrid) {
        FragColor = objectColor;
    } else if (GLOW) {
        FragColor = vec4(objectColor.rgb * 100000, objectColor.a);
    } else {
        float fade = smoothstep(0.0, 10.0, lightIntensity * 10);
        FragColor = vec4(objectColor.rgb * fade, objectColor.a);
    }})glsl";

// ─── Physics & coordinate constants ──────────────────────────────────────────
// Coordinate system: positions stored in "render units" (r.u.)
//   1 r.u. = SIM_TO_METERS metres  →  1 r.u. = 50,000 km
// Time:  1 real second = TIME_SCALE physics seconds
//   At 1× speed Earth completes one orbit in ~90 real seconds.
const double G             = 6.6743e-11;   // m³ kg⁻¹ s⁻²
const float  c_light       = 299792458.0f; // m/s
const double SIM_TO_METERS = 5e7;          // 1 r.u. = 50,000 km
const double TIME_SCALE    = 3.51e5;       // 1 real-s ≈ 4 sim-days

// ─── Camera & global state ────────────────────────────────────────────────────

bool running  = true;
bool pause    = false;

glm::vec3 cameraPos   = glm::vec3(0.0f, 10000.0f, 300.0f);
glm::vec3 cameraFront = glm::vec3(0.0f, -0.9998f, -0.0175f);
glm::vec3 cameraUp    = glm::vec3(0.0f,  1.0f,    0.0f);
float lastX     = 400.0f, lastY = 300.0f;
float yaw       = -90.0f;
float pitch     = -89.0f;
float deltaTime = 0.0f;
float lastFrame = 0.0f;

// Feature 1 – speed multiplier
float speedMultiplier = 1.0f;

// Feature 4 – scene mode
enum SceneMode { SOLAR_SYSTEM, SLINGSHOT };
SceneMode sceneMode = SOLAR_SYSTEM;

// Slingshot tracking state
bool  slingshotClosestPassed = false;
float slingshotSpeedBefore   = -1.0f;
float slingshotSpeedAfter    = -1.0f;
float slingshotMinDist       = 1e30f;

// Throttled terminal output: print once every PRINT_EVERY frames
static const int PRINT_EVERY = 60;
int frameCount = 0;

float initMass = 1e22f;

// ─── Forward declarations (GL / math helpers, no Object dependency) ───────────

GLFWwindow* StartGLU();
GLuint      CreateShaderProgram(const char* vs, const char* fs);
void        CreateVBOVAO(GLuint& VAO, GLuint& VBO, const float* verts, size_t count);
void        UpdateCam(GLuint shaderProgram, glm::vec3 camPos);
void        keyCallback(GLFWwindow*, int, int, int, int);
void        mouseButtonCallback(GLFWwindow*, int, int, int);
void        scroll_callback(GLFWwindow*, double, double);
void        mouse_callback(GLFWwindow*, double, double);
glm::vec3   sphericalToCartesian(float r, float theta, float phi);
void        DrawGrid(GLuint shaderProgram, GLuint gridVAO, size_t vertexCount);

// ─── Trail length ─────────────────────────────────────────────────────────────

static const int TRAIL_LENGTH = 50;

// ─── Object class ─────────────────────────────────────────────────────────────

class Object {
public:
    GLuint    VAO, VBO;
    GLuint    trailVAO, trailVBO;
    std::string name;

    glm::vec3 position     = glm::vec3(0.0f);
    glm::vec3 velocity     = glm::vec3(0.0f);
    glm::vec3 accel        = glm::vec3(0.0f);  // Verlet: a(t) from previous step
    size_t    vertexCount;
    glm::vec4 color        = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);

    bool  Initalizing  = false;
    bool  Launched     = false;
    bool  glow         = false;

    double mass;
    float  density;
    float  radius;        // physical radius in r.u. (used for collision)
    float  displayRadius; // visual override in r.u. (0 = auto-scale)

    std::deque<glm::vec3> trailPositions;

    Object(std::string n, glm::vec3 pos, glm::vec3 vel, double m,
           float dens   = 3344.0f,
           glm::vec4 col = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
           bool glow_   = false,
           float dispR  = 0.0f)
    {
        name          = n;
        position      = pos;
        velocity      = vel;
        mass          = m;
        density       = dens;
        color         = col;
        glow          = glow_;
        displayRadius = dispR;
        // Physical radius in render units
        radius = (float)(std::pow((3.0 * mass / density) /
                                  (4.0 * 3.14159265359), 1.0 / 3.0) / SIM_TO_METERS);

        std::vector<float> verts = Draw();
        vertexCount = verts.size();
        CreateVBOVAO(VAO, VBO, verts.data(), vertexCount);

        glGenVertexArrays(1, &trailVAO);
        glGenBuffers(1, &trailVBO);
        glBindVertexArray(trailVAO);
        glBindBuffer(GL_ARRAY_BUFFER, trailVBO);
        glBufferData(GL_ARRAY_BUFFER, TRAIL_LENGTH * 3 * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
    }

    // Visual radius: use displayRadius if set, otherwise scale physical radius up for visibility
    float GetRenderRadius() const {
        if (displayRadius > 0.0f) return displayRadius;
        // Preserve the old sizeRatio=30000 visual scale for user-placed objects
        return radius * (float)(SIM_TO_METERS / 30000.0);
    }

    std::vector<float> Draw() {
        std::vector<float> verts;
        const int stacks = 10, sectors = 10;
        float r = GetRenderRadius();

        for (int i = 0; i <= stacks; ++i) {
            float th1 = (float)i       / stacks  * glm::pi<float>();
            float th2 = (float)(i + 1) / stacks  * glm::pi<float>();
            for (int j = 0; j < sectors; ++j) {
                float ph1 = (float)j       / sectors * 2.0f * glm::pi<float>();
                float ph2 = (float)(j + 1) / sectors * 2.0f * glm::pi<float>();
                auto v1 = sphericalToCartesian(r, th1, ph1);
                auto v2 = sphericalToCartesian(r, th1, ph2);
                auto v3 = sphericalToCartesian(r, th2, ph1);
                auto v4 = sphericalToCartesian(r, th2, ph2);
                verts.insert(verts.end(), {v1.x,v1.y,v1.z, v2.x,v2.y,v2.z, v3.x,v3.y,v3.z});
                verts.insert(verts.end(), {v2.x,v2.y,v2.z, v4.x,v4.y,v4.z, v3.x,v3.y,v3.z});
            }
        }
        return verts;
    }

    void UpdateVertices() {
        auto verts = Draw();
        glBindBuffer(GL_ARRAY_BUFFER, VBO);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
    }

    glm::vec3 GetPos() const { return position; }

    // Collision check uses visual radius so objects visually collide when spheres touch
    float CheckCollision(const Object& other) const {
        float d = glm::length(other.position - position);
        return (GetRenderRadius() + other.GetRenderRadius() > d) ? -0.2f : 1.0f;
    }

    void DrawTrail(GLuint shaderProgram, GLint modelLoc, GLint objectColorLoc) {
        int n = (int)trailPositions.size();
        if (n < 2) return;

        std::vector<float> pts;
        pts.reserve(n * 3);
        for (const auto& p : trailPositions)
            pts.insert(pts.end(), {p.x, p.y, p.z});

        glBindBuffer(GL_ARRAY_BUFFER, trailVBO);
        glBufferSubData(GL_ARRAY_BUFFER, 0, pts.size() * sizeof(float), pts.data());

        glm::mat4 I(1.0f);
        glUniformMatrix4fv(modelLoc, 1, GL_FALSE, glm::value_ptr(I));
        glUniform1i(glGetUniformLocation(shaderProgram, "isGrid"), 1);
        glUniform1i(glGetUniformLocation(shaderProgram, "GLOW"),   0);

        glBindVertexArray(trailVAO);
        for (int i = 0; i < n - 1; ++i) {
            float alpha = (float)(i + 1) / (float)TRAIL_LENGTH * 0.85f;
            glUniform4f(objectColorLoc, color.r, color.g, color.b, alpha);
            glDrawArrays(GL_LINES, i, 2);
        }
        glBindVertexArray(0);
    }
};

// ─── Globals that depend on Object ───────────────────────────────────────────

std::vector<Object> objs;
std::vector<float>  gridVertices;
GLuint gridVAO = 0, gridVBO = 0;

// ─── Forward declarations (Object-dependent) ─────────────────────────────────

std::vector<float> CreateGridVertices(float size, int divisions, const std::vector<Object>& objs);
std::vector<float> UpdateGridVertices(std::vector<float> verts, const std::vector<Object>& objs);
void   ClearObjects();
void   ReinitGrid();
void   LoadSolarSystem();
void   LoadSlingshot();
double ComputeTotalEnergy();
void   PrintFrameInfo();
void   PrintStartupBubbles();

// ─── Scene management ─────────────────────────────────────────────────────────

void ClearObjects() {
    for (auto& o : objs) {
        glDeleteVertexArrays(1, &o.VAO);
        glDeleteBuffers(1,     &o.VBO);
        glDeleteVertexArrays(1, &o.trailVAO);
        glDeleteBuffers(1,     &o.trailVBO);
    }
    objs.clear();
}

void ReinitGrid() {
    if (gridVAO) {
        glDeleteVertexArrays(1, &gridVAO);
        glDeleteBuffers(1,     &gridVBO);
    }
    gridVertices = CreateGridVertices(20000.0f, 25, objs);
    CreateVBOVAO(gridVAO, gridVBO, gridVertices.data(), gridVertices.size());
}

// Feature 2 ── Real Solar System: Sun + inner planets (NASA values)
// Positions:  r_SI / SIM_TO_METERS  (planet on +x axis, orbit in x-z plane)
// Velocities: v_SI / SIM_TO_METERS  (tangential, in -z for CCW orbit from above)
void LoadSolarSystem() {
    ClearObjects();
    slingshotClosestPassed = false;
    slingshotSpeedBefore = slingshotSpeedAfter = -1.0f;
    slingshotMinDist = 1e30f;

    const double vS = 1.0 / SIM_TO_METERS; // converts m/s → r.u./sim_s

    // Sun  (mass 1.989e30 kg, density 1408 kg/m³)
    objs.emplace_back("Sun",
        glm::vec3(0, 0, 0), glm::vec3(0, 0, 0),
        1.989e30, 1408.0f,
        glm::vec4(1.0f, 0.929f, 0.176f, 1.0f), /*glow=*/true, /*dispR=*/150.0f);

    // Mercury  (r = 57.9e9 m → 1158 r.u.,  v = 47870 m/s)
    objs.emplace_back("Mercury",
        glm::vec3(1158, 0, 0), glm::vec3(0, 0, -(float)(47870 * vS)),
        3.285e23, 5427.0f,
        glm::vec4(0.65f, 0.65f, 0.65f, 1.0f), false, 20.0f);

    // Venus  (r = 108.2e9 m → 2164 r.u.,  v = 35020 m/s)
    objs.emplace_back("Venus",
        glm::vec3(2164, 0, 0), glm::vec3(0, 0, -(float)(35020 * vS)),
        4.867e24, 5243.0f,
        glm::vec4(0.9f, 0.75f, 0.4f, 1.0f), false, 30.0f);

    // Earth  (r = 149.6e9 m → 2992 r.u.,  v = 29780 m/s)
    objs.emplace_back("Earth",
        glm::vec3(2992, 0, 0), glm::vec3(0, 0, -(float)(29780 * vS)),
        5.972e24, 5515.0f,
        glm::vec4(0.2f, 0.5f, 1.0f, 1.0f), false, 35.0f);

    // Mars  (r = 227.9e9 m → 4558 r.u.,  v = 24070 m/s)
    objs.emplace_back("Mars",
        glm::vec3(4558, 0, 0), glm::vec3(0, 0, -(float)(24070 * vS)),
        6.39e23, 3933.0f,
        glm::vec4(0.85f, 0.35f, 0.15f, 1.0f), false, 25.0f);

    // Top-down camera
    cameraPos = glm::vec3(0.0f, 10000.0f, 300.0f);
    pitch = -89.0f; yaw = -90.0f;
    cameraFront = glm::normalize(glm::vec3(
        std::cos(glm::radians(yaw)) * std::cos(glm::radians(pitch)),
        std::sin(glm::radians(pitch)),
        std::sin(glm::radians(yaw)) * std::cos(glm::radians(pitch))));
}

// Feature 4 ── Gravitational slingshot demo
// A probe (green) approaches a massive moving planet (orange) from behind.
// In the planet's frame gravity deflects the probe elastically; in the lab
// frame the probe exits faster — free Δv from the planet's kinetic energy.
void LoadSlingshot() {
    ClearObjects();
    slingshotClosestPassed = false;
    slingshotSpeedBefore = slingshotSpeedAfter = -1.0f;
    slingshotMinDist = 1e30f;

    const double vS = 1.0 / SIM_TO_METERS;

    // Massive planet (~10× Jupiter) drifting in +x at ~13 km/s
    float vPlanet = (float)(13070 * vS);
    objs.emplace_back("Planet",
        glm::vec3(0, 0, 0), glm::vec3(vPlanet, 0, 0),
        1.9e28, 1326.0f,
        glm::vec4(0.8f, 0.6f, 0.3f, 1.0f), /*glow=*/true, /*dispR=*/120.0f);

    // Probe: same vx as planet (key condition for slingshot), approaching in +z
    // x-offset of 20 r.u. from the planet's future position → close flyby
    float vProbeZ = (float)(60000 * vS); // 60 km/s approach
    objs.emplace_back("Probe",
        glm::vec3(20, 0, -1500), glm::vec3(vPlanet, 0, vProbeZ),
        1000.0, 3000.0f,
        glm::vec4(0.0f, 1.0f, 0.5f, 1.0f), false, 15.0f);

    // Side-angle camera
    cameraPos = glm::vec3(-1500.0f, 2500.0f, -1000.0f);
    pitch = -40.0f; yaw = 25.0f;
    cameraFront = glm::normalize(glm::vec3(
        std::cos(glm::radians(yaw)) * std::cos(glm::radians(pitch)),
        std::sin(glm::radians(pitch)),
        std::sin(glm::radians(yaw)) * std::cos(glm::radians(pitch))));
}

// ─── Terminal output ──────────────────────────────────────────────────────────

void PrintStartupBubbles() {
    std::cout << "\n";
    std::cout << "╔══════════════════════════════════════════════════════════════════╗\n";
    std::cout << "║         GRAVITY SIMULATION  —  PHYSICS EDUCATIONAL GUIDE         ║\n";
    std::cout << "╚══════════════════════════════════════════════════════════════════╝\n\n";

    std::cout << "┌─[1] VELOCITY VERLET INTEGRATION ──────────────────────────────────\n";
    std::cout << "│  Euler (naive):   x += v·dt;  v += a·dt\n";
    std::cout << "│    → Energy DRIFTS: each step injects a small error that compounds.\n";
    std::cout << "│      Orbits slowly spiral outward — physically wrong.\n";
    std::cout << "│\n";
    std::cout << "│  Velocity Verlet (symplectic):\n";
    std::cout << "│    x(t+dt) = x(t) + v(t)·dt + ½a(t)·dt²\n";
    std::cout << "│    a(t+dt) = ΣF(x(t+dt)) / m          ← forces at NEW position\n";
    std::cout << "│    v(t+dt) = v(t) + ½(a(t)+a(t+dt))·dt ← average acceleration\n";
    std::cout << "│    → Time-reversible, conserves phase-space volume (Liouville).\n";
    std::cout << "│      Total mechanical energy stays near-constant for millions of steps.\n";
    std::cout << "│  Watch the E_mech readout below — it barely moves.\n";
    std::cout << "│  Keys: = / -  (or numpad +/-)  →  speed 0.1× to 10×\n";
    std::cout << "└───────────────────────────────────────────────────────────────────\n\n";

    std::cout << "┌─[2] REAL SOLAR SYSTEM  (Sun, Mercury, Venus, Earth, Mars) ────────\n";
    std::cout << "│  Masses, orbital radii, and velocities from NASA planetary data.\n";
    std::cout << "│  Scale:  1 render-unit = 50,000 km\n";
    std::cout << "│  Time:   1 real second ≈ 4 simulation days  (TIME_SCALE = 3.51×10⁵)\n";
    std::cout << "│          → Earth completes one full orbit in ~90 real seconds\n";
    std::cout << "│  Kepler's laws emerge from Newton's inverse-square gravity alone:\n";
    std::cout << "│    1st: Orbits are ellipses  (circular here: zero eccentricity ICs)\n";
    std::cout << "│    2nd: Equal areas swept in equal time  (watch inner vs outer speed)\n";
    std::cout << "│    3rd: T² ∝ a³  — Mercury:88d, Earth:365d, Mars:687d\n";
    std::cout << "└───────────────────────────────────────────────────────────────────\n\n";

    std::cout << "┌─[3] LIVE PHYSICS HUD ─────────────────────────────────────────────\n";
    std::cout << "│  Every second the terminal prints for each body:\n";
    std::cout << "│    • velocity in km/s\n";
    std::cout << "│    • gravitational force with the central body in Newtons  F=GMm/r²\n";
    std::cout << "│    • kinetic energy in Joules  KE=½mv²\n";
    std::cout << "│  Kepler 3rd in the numbers: inner planets are faster (v ∝ 1/√r)\n";
    std::cout << "│  Newton: force drops as 1/r² — Mercury feels ~7× more than Earth\n";
    std::cout << "└───────────────────────────────────────────────────────────────────\n\n";

    std::cout << "┌─[4] GRAVITATIONAL SLINGSHOT  (press T to switch scene) ───────────\n";
    std::cout << "│  A probe flies close to a MOVING massive body and gains speed.\n";
    std::cout << "│  Why it works:\n";
    std::cout << "│    In the planet's rest frame, gravity is elastic: the probe enters\n";
    std::cout << "│    and exits with the same speed but a different direction.\n";
    std::cout << "│    Back in the lab frame, the probe has gained ≈ 2V_planet in the\n";
    std::cout << "│    direction of the planet's motion — free Δv, zero propellant.\n";
    std::cout << "│  Real missions that used this:\n";
    std::cout << "│    Voyager 1 & 2 (Jupiter + Saturn flybys)\n";
    std::cout << "│    Cassini: gained +15.7 km/s from Jupiter in December 2000\n";
    std::cout << "│    New Horizons: Jupiter flyby shaved 3 years off Pluto journey\n";
    std::cout << "│  Terminal shows probe speed BEFORE and AFTER closest approach.\n";
    std::cout << "└───────────────────────────────────────────────────────────────────\n\n";

    std::cout << "  Controls: WASD = camera  |  Mouse = look  |  Scroll = zoom\n";
    std::cout << "            K (hold) = pause  |  Q = quit  |  T = toggle scene\n";
    std::cout << "            = / -  (numpad +/-)  =  speed up / slow down\n";
    std::cout << "  (Terminal physics readout updates once per second)\n\n";
}

double ComputeTotalEnergy() {
    double KE = 0.0, PE = 0.0;
    for (const auto& o : objs) {
        double vSI = (double)glm::length(o.velocity) * SIM_TO_METERS;
        KE += 0.5 * o.mass * vSI * vSI;
    }
    for (int i = 0; i < (int)objs.size(); i++) {
        for (int j = i + 1; j < (int)objs.size(); j++) {
            double r = (double)glm::length(objs[j].position - objs[i].position) * SIM_TO_METERS;
            if (r > 0.0) PE -= G * objs[i].mass * objs[j].mass / r;
        }
    }
    return KE + PE;
}

void PrintFrameInfo() {
    if (objs.empty()) return;

    // Find the most massive object (Sun / central Planet) for reference
    int refIdx = 0;
    for (int i = 1; i < (int)objs.size(); i++)
        if (objs[i].mass > objs[refIdx].mass) refIdx = i;

    double E = ComputeTotalEnergy();

    // ── Feature 1: Verlet energy line ────────────────────────────────────────
    std::cout << "[VERLET] Symplectic integrator: energy conserved vs Euler secular drift"
              << "  |  Speed: " << std::fixed << std::setprecision(1) << speedMultiplier << "x"
              << "  |  E_mech: " << std::scientific << std::setprecision(4) << E << " J\n";

    // ── Feature 2: Planet velocities and distances ────────────────────────────
    if (sceneMode == SOLAR_SYSTEM) {
        std::cout << "[PLANETS]";
        for (int i = 0; i < (int)objs.size(); i++) {
            if (i == refIdx) continue;
            double v_kmps = (double)glm::length(objs[i].velocity) * SIM_TO_METERS / 1000.0;
            double r_AU   = (double)glm::length(objs[i].position - objs[refIdx].position)
                            * SIM_TO_METERS / 1.496e11;
            std::cout << "  " << objs[i].name << ": "
                      << std::fixed << std::setprecision(1) << v_kmps << " km/s  "
                      << std::setprecision(3) << r_AU << " AU |";
        }
        std::cout << "\n";
    }

    // ── Feature 3: Full per-body HUD ─────────────────────────────────────────
    std::cout << "┌── PHYSICS HUD ────────────────────────────────────────────────────────────\n";
    for (int i = 0; i < (int)objs.size(); i++) {
        const auto& o = objs[i];
        double vSI = (double)glm::length(o.velocity) * SIM_TO_METERS;       // m/s
        double rSI = (double)glm::length(o.position - objs[refIdx].position) * SIM_TO_METERS; // m
        double F   = (i != refIdx && rSI > 1e3)
                     ? G * objs[refIdx].mass * o.mass / (rSI * rSI) : 0.0;
        double KE  = 0.5 * o.mass * vSI * vSI;
        std::cout << "│  " << std::left  << std::setw(8) << o.name
                  << "  v="  << std::right << std::setw(8) << std::fixed << std::setprecision(2)
                  << vSI / 1000.0 << " km/s"
                  << "  F_ref=" << std::setw(12) << std::scientific << std::setprecision(3) << F << " N"
                  << "  KE=" << std::setw(12) << KE << " J\n";
    }
    std::cout << "└───────────────────────────────────────────────────────────────────────────\n";

    // ── Feature 4: Slingshot status ──────────────────────────────────────────
    if (sceneMode == SLINGSHOT && objs.size() >= 2) {
        std::cout << "[SLINGSHOT] Probe steals speed from moving planet — no fuel needed.";
        if (slingshotSpeedAfter >= 0.0f) {
            double vb = slingshotSpeedBefore * SIM_TO_METERS / 1000.0;
            double va = slingshotSpeedAfter  * SIM_TO_METERS / 1000.0;
            std::cout << "  Before: " << std::fixed << std::setprecision(2) << vb << " km/s"
                      << "  After: " << va << " km/s"
                      << "  Δv = +" << (va - vb) << " km/s  ← free speed from gravity!\n";
        } else if (slingshotSpeedBefore >= 0.0f) {
            double vb = slingshotSpeedBefore * SIM_TO_METERS / 1000.0;
            std::cout << "  Approach speed: " << std::fixed << std::setprecision(2) << vb << " km/s"
                      << (slingshotClosestPassed ? "  [past closest approach, recording exit...]"
                                                 : "  [approaching closest point...]") << "\n";
        } else {
            std::cout << "  Probe inbound — flyby not yet started.\n";
        }
    }

    std::cout << "\n";
}

// ─── main ─────────────────────────────────────────────────────────────────────

int main() {
    PrintStartupBubbles();

    GLFWwindow* window = StartGLU();
    if (!window) return -1;

    GLuint shaderProgram = CreateShaderProgram(vertexShaderSource, fragmentShaderSource);
    GLint  modelLoc       = glGetUniformLocation(shaderProgram, "model");
    GLint  objectColorLoc = glGetUniformLocation(shaderProgram, "objectColor");
    glUseProgram(shaderProgram);

    glfwSetCursorPosCallback(window, mouse_callback);
    glfwSetScrollCallback(window, scroll_callback);
    glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_DISABLED);

    glm::mat4 projection = glm::perspective(glm::radians(45.0f), 800.0f / 600.0f, 0.1f, 750000.0f);
    glUniformMatrix4fv(glGetUniformLocation(shaderProgram, "projection"),
                       1, GL_FALSE, glm::value_ptr(projection));

    LoadSolarSystem();
    ReinitGrid();

    while (!glfwWindowShouldClose(window) && running) {
        float currentFrame = glfwGetTime();
        deltaTime  = currentFrame - lastFrame;
        lastFrame  = currentFrame;
        ++frameCount;

        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        glfwSetKeyCallback(window, keyCallback);
        glfwSetMouseButtonCallback(window, mouseButtonCallback);
        UpdateCam(shaderProgram, cameraPos);

        // Mass-grow for user-placed object being sized
        if (!objs.empty() && objs.back().Initalizing) {
            if (glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS) {
                objs.back().mass   *= 1.0 + 1.0 * deltaTime;
                objs.back().radius  = (float)(std::pow(
                    (3.0 * objs.back().mass / objs.back().density) / (4.0 * 3.14159265359),
                    1.0 / 3.0) / SIM_TO_METERS);
                objs.back().UpdateVertices();
            }
        }

        // ── Velocity Verlet integration (Feature 1) ───────────────────────
        if (!pause) {
            double dt = (double)deltaTime * (double)speedMultiplier * TIME_SCALE;

            // Step 1 — advance positions: x(t+dt) = x(t) + v·dt + ½a·dt²
            for (auto& o : objs) {
                if (o.Initalizing) continue;
                o.trailPositions.push_back(o.position);
                if ((int)o.trailPositions.size() > TRAIL_LENGTH)
                    o.trailPositions.pop_front();
                o.position += o.velocity * (float)dt + 0.5f * o.accel * (float)(dt * dt);
            }

            // Step 2 — recompute accelerations at the new positions
            //          a_SI = G·Mⱼ / r²  [m/s²]
            //          a_ru = a_SI / SIM_TO_METERS  [r.u./sim_s²]
            std::vector<glm::vec3> newAccels(objs.size(), glm::vec3(0.0f));
            for (int i = 0; i < (int)objs.size(); i++) {
                if (objs[i].Initalizing) continue;
                for (int j = 0; j < (int)objs.size(); j++) {
                    if (i == j || objs[j].Initalizing) continue;
                    glm::dvec3 diff    = glm::dvec3(objs[j].position - objs[i].position);
                    double     dist_ru = glm::length(diff);
                    if (dist_ru < 1e-9) continue;
                    double dist_m = dist_ru * SIM_TO_METERS;
                    double acc_ru = G * objs[j].mass / (dist_m * dist_m) / SIM_TO_METERS;
                    newAccels[i] += glm::vec3(glm::normalize(diff) * acc_ru);
                }
            }

            // Step 3 — update velocities with the average acceleration:
            //          v(t+dt) = v(t) + ½(a(t)+a(t+dt))·dt
            for (int i = 0; i < (int)objs.size(); i++) {
                if (objs[i].Initalizing) continue;
                objs[i].velocity += 0.5f * (objs[i].accel + newAccels[i]) * (float)dt;
                objs[i].accel     = newAccels[i];
                // Elastic collision bounce
                for (int j = 0; j < (int)objs.size(); j++)
                    if (i != j) objs[i].velocity *= objs[i].CheckCollision(objs[j]);
            }

            // ── Slingshot tracking (Feature 4) ────────────────────────────
            if (sceneMode == SLINGSHOT && objs.size() >= 2) {
                float dist       = glm::length(objs[1].position - objs[0].position);
                float probeSpeed = glm::length(objs[1].velocity);

                if (!slingshotClosestPassed) {
                    // Record speed when probe first enters close range
                    if (slingshotSpeedBefore < 0.0f && dist < 600.0f)
                        slingshotSpeedBefore = probeSpeed;
                    // Detect closest approach: distance starts increasing
                    if (dist < slingshotMinDist) {
                        slingshotMinDist = dist;
                    } else if (slingshotMinDist < 1e29f && dist > slingshotMinDist * 1.05f) {
                        slingshotClosestPassed = true;
                    }
                } else {
                    // Record exit speed once probe is well clear
                    if (slingshotSpeedAfter < 0.0f && dist > 800.0f)
                        slingshotSpeedAfter = probeSpeed;
                }
            }
        }

        // Update mesh for user object being resized
        for (auto& o : objs)
            if (o.Initalizing) o.UpdateVertices();

        // ── Throttled terminal readout (~1 Hz) ────────────────────────────
        if (frameCount % PRINT_EVERY == 0) PrintFrameInfo();

        // ── Render grid ───────────────────────────────────────────────────
        glUseProgram(shaderProgram);
        glUniform4f(objectColorLoc, 1.0f, 1.0f, 1.0f, 0.25f);
        glUniform1i(glGetUniformLocation(shaderProgram, "isGrid"), 1);
        glUniform1i(glGetUniformLocation(shaderProgram, "GLOW"),   0);
        gridVertices = UpdateGridVertices(gridVertices, objs);
        glBindBuffer(GL_ARRAY_BUFFER, gridVBO);
        glBufferData(GL_ARRAY_BUFFER, gridVertices.size() * sizeof(float),
                     gridVertices.data(), GL_DYNAMIC_DRAW);
        DrawGrid(shaderProgram, gridVAO, gridVertices.size());

        // ── Render objects and their motion trails ────────────────────────
        for (auto& o : objs) {
            o.DrawTrail(shaderProgram, modelLoc, objectColorLoc);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), o.position);
            glUniformMatrix4fv(modelLoc, 1, GL_FALSE, glm::value_ptr(model));
            glUniform4f(objectColorLoc, o.color.r, o.color.g, o.color.b, o.color.a);
            glUniform1i(glGetUniformLocation(shaderProgram, "isGrid"), 0);
            glUniform1i(glGetUniformLocation(shaderProgram, "GLOW"),   o.glow ? 1 : 0);
            glBindVertexArray(o.VAO);
            glDrawArrays(GL_TRIANGLES, 0, o.vertexCount / 3);
        }

        glfwSwapBuffers(window);
        glfwPollEvents();
    }

    ClearObjects();
    glDeleteVertexArrays(1, &gridVAO);
    glDeleteBuffers(1,     &gridVBO);
    glDeleteProgram(shaderProgram);
    glfwTerminate();
    return 0;
}

// ─── GL setup helpers ─────────────────────────────────────────────────────────

GLFWwindow* StartGLU() {
    if (!glfwInit()) {
        std::cerr << "Failed to initialize GLFW." << std::endl;
        return nullptr;
    }
    GLFWwindow* window = glfwCreateWindow(800, 600, "Gravity Simulation", NULL, NULL);
    if (!window) {
        std::cerr << "Failed to create GLFW window." << std::endl;
        glfwTerminate();
        return nullptr;
    }
    glfwMakeContextCurrent(window);
    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        std::cerr << "Failed to initialize GLEW." << std::endl;
        glfwTerminate();
        return nullptr;
    }
    glEnable(GL_DEPTH_TEST);
    glViewport(0, 0, 800, 600);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    return window;
}

GLuint CreateShaderProgram(const char* vertexSource, const char* fragmentSource) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vertexSource, nullptr);
    glCompileShader(vs);
    GLint ok;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512]; glGetShaderInfoLog(vs, 512, nullptr, log);
        std::cerr << "Vertex shader compilation failed: " << log << std::endl;
    }

    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fragmentSource, nullptr);
    glCompileShader(fs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512]; glGetShaderInfoLog(fs, 512, nullptr, log);
        std::cerr << "Fragment shader compilation failed: " << log << std::endl;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512]; glGetProgramInfoLog(prog, 512, nullptr, log);
        std::cerr << "Shader program linking failed: " << log << std::endl;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return prog;
}

void CreateVBOVAO(GLuint& VAO, GLuint& VBO, const float* vertices, size_t vertexCount) {
    glGenVertexArrays(1, &VAO);
    glGenBuffers(1, &VBO);
    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, vertexCount * sizeof(float), vertices, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);
}

void UpdateCam(GLuint shaderProgram, glm::vec3 camPos) {
    glUseProgram(shaderProgram);
    glm::mat4 view = glm::lookAt(camPos, camPos + cameraFront, cameraUp);
    glUniformMatrix4fv(glGetUniformLocation(shaderProgram, "view"),
                       1, GL_FALSE, glm::value_ptr(view));
}

// ─── Input callbacks ──────────────────────────────────────────────────────────

void keyCallback(GLFWwindow* window, int key, int scancode, int action, int mods) {
    float camSpeed    = 10000.0f * deltaTime;
    bool  shiftHeld   = (mods & GLFW_MOD_SHIFT) != 0;

    // Camera movement (polled, smooth hold)
    if (glfwGetKey(window, GLFW_KEY_W) == GLFW_PRESS) cameraPos += camSpeed * cameraFront;
    if (glfwGetKey(window, GLFW_KEY_S) == GLFW_PRESS) cameraPos -= camSpeed * cameraFront;
    if (glfwGetKey(window, GLFW_KEY_A) == GLFW_PRESS)
        cameraPos -= camSpeed * glm::normalize(glm::cross(cameraFront, cameraUp));
    if (glfwGetKey(window, GLFW_KEY_D) == GLFW_PRESS)
        cameraPos += camSpeed * glm::normalize(glm::cross(cameraFront, cameraUp));
    if (glfwGetKey(window, GLFW_KEY_SPACE)      == GLFW_PRESS) cameraPos += camSpeed * cameraUp;
    if (glfwGetKey(window, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS) cameraPos -= camSpeed * cameraUp;

    if (glfwGetKey(window, GLFW_KEY_K) == GLFW_PRESS)   pause = true;
    if (glfwGetKey(window, GLFW_KEY_K) == GLFW_RELEASE) pause = false;
    if (glfwGetKey(window, GLFW_KEY_Q) == GLFW_PRESS)   running = false;

    // Feature 1 — speed multiplier (= / - or numpad +/-)
    if ((key == GLFW_KEY_EQUAL || key == GLFW_KEY_KP_ADD)
        && (action == GLFW_PRESS || action == GLFW_REPEAT)) {
        speedMultiplier = std::min(10.0f, speedMultiplier + 0.5f);
        std::cout << "[VERLET] Speed: " << std::fixed << std::setprecision(1)
                  << speedMultiplier << "x\n";
    }
    if ((key == GLFW_KEY_MINUS || key == GLFW_KEY_KP_SUBTRACT)
        && (action == GLFW_PRESS || action == GLFW_REPEAT)) {
        speedMultiplier = std::max(0.1f, speedMultiplier - 0.5f);
        std::cout << "[VERLET] Speed: " << std::fixed << std::setprecision(1)
                  << speedMultiplier << "x\n";
    }

    // Feature 4 — scene toggle (T)
    if (key == GLFW_KEY_T && action == GLFW_PRESS) {
        if (sceneMode == SOLAR_SYSTEM) {
            sceneMode = SLINGSHOT;
            LoadSlingshot();
            std::cout << "[SLINGSHOT] Scene loaded. Probe approaches from below — watch for Δv.\n";
        } else {
            sceneMode = SOLAR_SYSTEM;
            LoadSolarSystem();
            std::cout << "[SOLAR SYSTEM] Scene loaded.\n";
        }
        ReinitGrid();
    }

    // Arrow keys — position user-placed object
    if (!objs.empty() && objs.back().Initalizing) {
        float step = objs.back().GetRenderRadius() * 0.2f;
        if (key == GLFW_KEY_UP    && (action == GLFW_PRESS || action == GLFW_REPEAT))
            objs.back().position[shiftHeld ? 2 : 1] += step;
        if (key == GLFW_KEY_DOWN  && (action == GLFW_PRESS || action == GLFW_REPEAT))
            objs.back().position[shiftHeld ? 2 : 1] -= step;
        if (key == GLFW_KEY_RIGHT && (action == GLFW_PRESS || action == GLFW_REPEAT))
            objs.back().position[0] += step;
        if (key == GLFW_KEY_LEFT  && (action == GLFW_PRESS || action == GLFW_REPEAT))
            objs.back().position[0] -= step;
    }
}

void mouse_callback(GLFWwindow* window, double xpos, double ypos) {
    float xoff = ((float)xpos - lastX) * 0.1f;
    float yoff = (lastY - (float)ypos) * 0.1f;
    lastX = (float)xpos; lastY = (float)ypos;
    yaw   += xoff;
    pitch  = std::max(-89.0f, std::min(89.0f, pitch + yoff));
    cameraFront = glm::normalize(glm::vec3(
        std::cos(glm::radians(yaw)) * std::cos(glm::radians(pitch)),
        std::sin(glm::radians(pitch)),
        std::sin(glm::radians(yaw)) * std::cos(glm::radians(pitch))));
}

void mouseButtonCallback(GLFWwindow* window, int button, int action, int mods) {
    if (button == GLFW_MOUSE_BUTTON_LEFT) {
        if (action == GLFW_PRESS) {
            objs.emplace_back("Object", glm::vec3(0,0,0), glm::vec3(0,0,0), (double)initMass);
            objs.back().Initalizing = true;
        }
        if (action == GLFW_RELEASE && !objs.empty()) {
            objs.back().Initalizing = false;
            objs.back().Launched    = true;
        }
    }
    if (!objs.empty() && button == GLFW_MOUSE_BUTTON_RIGHT
        && objs.back().Initalizing && action == GLFW_PRESS) {
        objs.back().mass *= 1.2;
    }
}

void scroll_callback(GLFWwindow* window, double xoffset, double yoffset) {
    float spd = 250000.0f * deltaTime;
    if      (yoffset > 0) cameraPos += spd * cameraFront;
    else if (yoffset < 0) cameraPos -= spd * cameraFront;
}

// ─── Geometry helpers ─────────────────────────────────────────────────────────

glm::vec3 sphericalToCartesian(float r, float theta, float phi) {
    return glm::vec3(
        r * std::sin(theta) * std::cos(phi),
        r * std::cos(theta),
        r * std::sin(theta) * std::sin(phi));
}

void DrawGrid(GLuint shaderProgram, GLuint gridVAO, size_t vertexCount) {
    glUseProgram(shaderProgram);
    glm::mat4 model(1.0f);
    glUniformMatrix4fv(glGetUniformLocation(shaderProgram, "model"),
                       1, GL_FALSE, glm::value_ptr(model));
    glBindVertexArray(gridVAO);
    glDrawArrays(GL_LINES, 0, vertexCount / 3);
    glBindVertexArray(0);
}

std::vector<float> CreateGridVertices(float size, int divisions, const std::vector<Object>& objs) {
    std::vector<float> verts;
    float step = size / divisions;
    float half = size / 2.0f;

    for (int yStep = 3; yStep <= 3; ++yStep) {
        float y = -half * 0.3f + yStep * step;
        for (int z = 0; z <= divisions; ++z) {
            float zv = -half + z * step;
            for (int x = 0; x < divisions; ++x) {
                float xs = -half + x * step, xe = xs + step;
                verts.insert(verts.end(), {xs, y, zv, xe, y, zv});
            }
        }
    }
    for (int x = 0; x <= divisions; ++x) {
        float xv = -half + x * step;
        for (int yStep = 3; yStep <= 3; ++yStep) {
            float y = -half * 0.3f + yStep * step;
            for (int z = 0; z < divisions; ++z) {
                float zs = -half + z * step, ze = zs + step;
                verts.insert(verts.end(), {xv, y, zs, xv, y, ze});
            }
        }
    }
    return verts;
}

// Grid warp: Schwarzschild embedding — each vertex is depressed by the
// relativistic radial distance dz = 2√(rs·(r−rs)) for each mass.
// Converted to render units and amplified for visibility.
std::vector<float> UpdateGridVertices(std::vector<float> verts, const std::vector<Object>& objs) {
    // Centre-of-mass Y to keep the grid vertically anchored
    double totalMass = 0.0, comY = 0.0;
    for (const auto& o : objs) {
        if (o.Initalizing) continue;
        comY      += o.mass * o.position.y;
        totalMass += o.mass;
    }
    if (totalMass > 0.0) comY /= totalMass;

    float maxY = -std::numeric_limits<float>::infinity();
    for (int i = 0; i < (int)verts.size(); i += 3)
        maxY = std::max(maxY, verts[i + 1]);
    float vertShift = (float)comY - maxY;

    for (int i = 0; i < (int)verts.size(); i += 3) {
        glm::vec3 vp(verts[i], verts[i+1], verts[i+2]);
        float warp = 0.0f;
        for (const auto& o : objs) {
            float dist_ru = glm::length(o.GetPos() - vp);
            if (dist_ru < 1e-6f) continue;
            float dist_m = dist_ru * (float)SIM_TO_METERS;
            float rs     = (float)(2.0 * G * o.mass) / (c_light * c_light);
            float inner  = rs * (dist_m - rs);
            if (inner > 0.0f)
                warp += 2.0f * std::sqrt(inner) / (float)SIM_TO_METERS * 50.0f;
        }
        verts[i + 1] = warp - std::abs(vertShift);
    }
    return verts;
}
