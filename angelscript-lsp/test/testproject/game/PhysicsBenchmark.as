

int minLifeTimeSeconds = 10;
int maxLifeTimeSeconds = 30;

bool doRecycle = true;

const float bodySize = 10;
const int maxBodies = 0;
// We are to spawn objects within the defined bounds around the defined spawn position.
vector3df SpawnBounds = vector3df(800, 150, 800);
vector3df SpawnPosition = vector3df(-800, 400, -800);

Texture@ boxTexture;

using namespace IrrAPI::Rendering;
using namespace IrrAPI::SceneSystem;

class ParticleObject
{
    DynamicBody@ body; // A body handle.
    ScriptedMesh@ mesh; // A mesh handle.'

    uint64 startTime;
    float endTimer;
}

class DemoLightSceneNode : SceneNode
{
    void onRegisterSceneNode()
    {
        SceneManager@ manager = GetSceneManager();
        manager.registerNodeForRendering(@this, ESceneNodeRenderPass::Light);
    }

    void render()
    {
        VideoDriver@ driver = GetVideoDriver();
        driver.addDynamicLight(sceneLight);
        // Add rendering code for the light here
    }

    DemoLightSceneNode()
    {
        // Initialization code for the light node
        sceneLight = IrrAPI::Rendering::Light();
        sceneLight.Direction = vector3df(0, 1, 0);
        sceneLight.Type = ELightType::Directional;
        sceneLight.CastShadows = true;
        sceneLight.AmbientColor = SColorf(0.1f, 0.1f, 0.1f, 1.0f);
        sceneLight.DiffuseColor = SColorf(1.0f, 1.0f, 1.0f, 1.0f);
        sceneLight.SpecularColor = SColorf(1.0f, 1.0f, 1.0f, 1.0f);

    }

    IrrAPI::Rendering::Light sceneLight;
}

class BenchmarkParticleNode : SceneNode
{
    void onRegisterSceneNode()
    {
        SceneManager@ manager = GetSceneManager();
        manager.registerNodeForRendering(this, ESceneNodeRenderPass::Solid);
        manager.isPathCamera(this);
    }

    void onFrame(uint timeMs)
    {
        uint64 currentTime = IrrAPI::Time::getRealTimeMS();

        uint activeCount = ParticleObjects.length();
        uint deadCount = 0;

        // Remove dead particles by swapping them with the last active particle.
        uint i = 0;

        while(i < activeCount)
        {
            ParticleObject@ particle = ParticleObjects[i];


            if(particle is null)
            {
                print("ERROR: Null particle at " + toString(i));
                ++i;
                continue;
            }

            if(int(currentTime - particle.startTime) >= particle.endTimer)
            {
                --activeCount;
                ++deadCount;

                if(i != activeCount)
                {
                    ParticleObject@ swappedParticle = ParticleObjects[activeCount];

                    @ParticleObjects[i] = swappedParticle;
                    @ParticleObjects[activeCount] = null;
                }
                else
                {
                    @ParticleObjects[activeCount] = null;
                }
            }
            else
            {
                ++i;
            }
        }

        // Remove the dead slots.
        while(ParticleObjects.length() > activeCount)
        {
            ParticleObjects.removeLast();
        }

        if(!doRecycle)
            return;

        // Spawn replacements.
        for(uint n = 0; n < deadCount; ++n)
        {
            ParticleObject@ particle = ParticleObject();

            particle.startTime = currentTime;
            particle.endTimer =
                rand.NextFloat(minLifeTimeSeconds, maxLifeTimeSeconds) * 1000.0f;

            vector3df position = vector3df(
                rand.NextFloat(spawningBounds.MinEdge.X, spawningBounds.MaxEdge.X),
                rand.NextFloat(spawningBounds.MinEdge.Y, spawningBounds.MaxEdge.Y),
                rand.NextFloat(spawningBounds.MinEdge.Z, spawningBounds.MaxEdge.Z)
            );

            int shapeType = rand.NextInt(0, 2);

            if(shapeType == 0)
            {
                @particle.body = buildCubePhysicsBody(position);
                @particle.mesh = boxMeshTemplate;
            }
            else if(shapeType == 1)
            {
                @particle.body = buildSpherePhysicsBody(position);
                @particle.mesh = sphereMeshTemplate;
            }
            else if(shapeType == 2)
            {
                @particle.body = buildCylinderPhysicsBody(position);
                @particle.mesh = cylinderMeshTemplate;
            }

            ParticleObjects.insertLast(particle);
        }
    }

    void render()
    {
        
        VideoDriver@ driver = GetVideoDriver();
        for(uint i = 0; i < ParticleObjects.length(); i++)
        {
            ParticleObject@ particle = ParticleObjects[i];

            matrix4 mat = particle.body.getTransformation();
            driver.setTransform(ETransformationState::World, mat);

            particle.mesh.Draw(driver);
        }
        
    }

   DynamicBody@ buildCubePhysicsBody(vector3df position)
    {
        auto size = vector3df(bodySize);
        return DynamicBody(ShapeType::Box, position, vector3df(0, 0, 0), size, 1.0f, true);
    }

    DynamicBody@ buildSpherePhysicsBody(vector3df position)
    {
        auto size = vector3df(bodySize);
        return DynamicBody(ShapeType::Sphere, position, vector3df(0, 0, 0), size, 1.0f, true);
    }

    DynamicBody@ buildCylinderPhysicsBody(vector3df position)
    {
        auto size = vector3df(bodySize);
        size.Z = bodySize / 2;
        size.X = bodySize / 2;
        return DynamicBody(ShapeType::Cylinder, position, vector3df(0, 0, 0), size, 1.0f, true);
    }

    BenchmarkParticleNode()
    {
        array<vector3df>@ SpawnPositions = array<vector3df>();
        SpawnPositions.resize(maxBodies);

        Material material = Material();
        //material.Lighting = false;
        material.DiffuseColor = SColor(255, 255, 255, 255);
        material.CullMode = ECullMode::Backface;
        material.ZWriteEnable = true;
        material.ZBuffer = true;
        material.setTexture(0, boxTexture);
        material.MaterialType = EMaterialType::Solid;
        material.setFlag(EMaterialFlags::TextureWrap, true);

        boxMeshTemplate.material = material;
        sphereMeshTemplate.material = material;
        cylinderMeshTemplate.material = material;

        vector3df Bounds = vector3df(SpawnBounds.X, SpawnBounds.Y, SpawnBounds.Z);
        vector3df halfBounds = SpawnBounds / 2.0f;
        vector3df minPos = Bounds - halfBounds;
        auto maxPos = Bounds + halfBounds;
        spawningBounds.addInternalPoint(minPos + SpawnPosition);
        spawningBounds.addInternalPoint(maxPos + SpawnPosition);

        array<float>@ Xarray = array<float>();
        Xarray.resize(maxBodies);
        array<float>@ Yarray = array<float>();
        Yarray.resize(maxBodies);
        auto@ Zarray = array<float>();
        Zarray.resize(maxBodies);
        
        rand.GetFloatArray(Xarray, spawningBounds.MinEdge.X, spawningBounds.MaxEdge.X);
        rand.GetFloatArray(Yarray, spawningBounds.MinEdge.Y, spawningBounds.MaxEdge.Y);
        rand.GetFloatArray(Zarray, spawningBounds.MinEdge.Z, spawningBounds.MaxEdge.Z);

        array<int> lifeTimers = array<int>();
        lifeTimers.resize(maxBodies);
        rand.GetIntArray(lifeTimers, minLifeTimeSeconds, maxLifeTimeSeconds); // Example range for life timers

        ParticleObjects.reserve(maxBodies);
        for(int i = 0; i < maxBodies; i++)
        {
            vector3df position = vector3df(Xarray[i], Yarray[i], Zarray[i]);


            int shapeType = rand.NextInt(0, 2); // Randomly choose between 0 (cube) and 1 (sphere)

            ParticleObject@ particle = ParticleObject();
            if(shapeType == 0)
            {
                @particle.body = buildCubePhysicsBody(position);
                @particle.mesh = boxMeshTemplate;
            }
            else if(shapeType == 1)
            {
                @particle.body = buildSpherePhysicsBody(position);
                @particle.mesh = sphereMeshTemplate;
            }
            else if(shapeType == 2)
            {
                @particle.body = buildCylinderPhysicsBody(position);
                @particle.mesh = cylinderMeshTemplate;
            }
            else
            {
                print("Unknown shape type: " + toString(shapeType));
            }
            particle.startTime = IrrAPI::Time::getRealTimeMS();
            particle.endTimer = rand.NextFloat(minLifeTimeSeconds, maxLifeTimeSeconds) * 1000; // Convert seconds to milliseconds
            ParticleObjects.insertLast(particle);


            //print();
        }
    }


    array<ParticleObject@> ParticleObjects = array<ParticleObject@>();
    ScriptedMesh@ boxMeshTemplate = GeometryCreator::createBoxMesh(bodySize);
    ScriptedMesh@ sphereMeshTemplate = GeometryCreator::createSphereMesh(bodySize / 2, 16, 16);
    ScriptedMesh@ cylinderMeshTemplate = GeometryCreator::createCylinderMesh(bodySize / 2, bodySize, 16);

    aabb3df spawningBounds = aabb3df();

}

Random rand = Random(1337);

irrlicht::Nodes::CameraSceneNode@ cameraNode = null;

[EntryPoint]
void main()
{
    string texturePath = "default_texture.jpg";
    VideoDriver@ driver = GetVideoDriver();

    if(driver is null)
    {
        print("Video driver not found.");
        return;
    }

    @boxTexture = driver.findTexture(texturePath);

    if(@boxTexture == null)
    {
        print("Texture not found: " + texturePath);
        //return;
        @boxTexture = driver.getTexture(0);

        if(@boxTexture == null)
        {
            print("Failed to load fallback texture.");
            return;
        }
    }


    ISceneNode@ rootNode = getRootSceneNode();

    //@cameraNode = irrlicht::Nodes::CameraSceneNode(rootNode);
    //SetActiveCamera(cameraNode);
    InputHandler::SetMouseCaptureState(true);
    

    BenchmarkParticleNode@ benchmarkNode = BenchmarkParticleNode();
    DemoLightSceneNode@ lightNode = DemoLightSceneNode();
    rootNode.addChild(lightNode);
    rootNode.addChild(benchmarkNode);
}